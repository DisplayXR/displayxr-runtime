// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get's core (src/xrt/targets/get/get_core.c): the catalog model,
 *         the plan and the trust decisions of ADR-064 steps 2 and 3.
 *
 * dxr-get itself is Windows-only; its decisions are not. Everything the
 * machine contributes comes through `dxr_env`, faked here, so these run on
 * every platform CI builds.
 *
 * What must hold (docs/specs/runtime/dxr-get.md, component-catalog.md):
 *  - a schema-2 catalog and a schema-1 catalog of the same components give
 *    the same plan, and the schema-1 names keep resolving (fallback);
 *  - the plan JSON keeps the shape deployed installers scan: one FLAT object
 *    per action with `component` first;
 *  - an item whose runtime range or class ABI excludes this machine's runtime
 *    is refused with its own code, and the runtime is never downgraded to fit;
 *  - prerequisites come before what needs them, an external prerequisite's
 *    own asset before its item, and the total size is known up front;
 *  - every asset is signed by a signer delegated to its OWN publisher;
 *  - an item installed at the catalog's version is not downloaded again;
 *  - receipts drive `list --installed`, `outdated` and the dependents check.
 */

#include "catch_amalgamated.hpp"

#include "get_core.h"
#include "get_sig.h"
#include "get_terms_text.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

const time_t NOW = 1795000000; // 2026-11-17, inside every fixture's validity

// The registry and the file system do not care about case; neither does the fake.
struct NoCase
{
	bool
	operator()(const std::string &a, const std::string &b) const
	{
		return std::lexicographical_compare(
		    a.begin(), a.end(), b.begin(), b.end(),
		    [](unsigned char x, unsigned char y) { return std::tolower(x) < std::tolower(y); });
	}
};

/*
 * Every external prerequisite with an asset names its licence (fail closed, dxr-get.md
 * § Third-party licence acceptance), so the fixture catalogs give each one this FIXTURE
 * hash. A Machine has accepted it before (prior_terms) unless a test says otherwise, so
 * tests about something else plan as they would on a machine that already agreed.
 */
#define SHA_TERMS_FIXTURE "3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f3f"

struct Machine
{
	std::map<std::string, std::string, NoCase> sz; // "HKLM\...\Value" -> data
	bool prior_terms = true; // AcceptedTerms\<any>\Sha256 = SHA_TERMS_FIXTURE, unless sz says otherwise
	std::map<std::string, uint32_t, NoCase> dword; // "key|value" -> data
	std::set<std::string, NoCase> keys, files, services;
	bool services_readable = true;
	std::vector<dxr_edid_id> edids;
	std::vector<dxr_usb_id> usb;
	std::map<std::string, dxr_receipt> receipts;
	std::map<std::string, uint64_t> cached; // sha256 -> bytes in the download cache
	std::map<std::string, std::string> pkgs; // dpkg: installed package -> version

	// --assume-runtime / --assume-abi, as dxr-get's command line sets them.
	const char *assume_runtime = nullptr;
	std::vector<std::pair<const char *, int>> assume_abi;

	dxr_env
	env()
	{
		dxr_env e = {};
		e.user = this;
		e.assume_runtime = assume_runtime;
		for (auto &a : assume_abi) {
			e.assume_abi[e.n_assume_abi].item_class = a.first;
			e.assume_abi[e.n_assume_abi].major = a.second;
			e.n_assume_abi++;
		}
		e.reg_sz = [](void *u, const char *p, char *out, size_t n) {
			auto *mm = static_cast<Machine *>(u);
			auto &m = mm->sz;
			auto it = m.find(p);
			if (it == m.end()) {
				const std::string path = p;
				const std::string tail = "\\Sha256";
				if (mm->prior_terms && path.find("\\Catalog\\AcceptedTerms\\") != std::string::npos &&
				    path.size() > tail.size() &&
				    path.compare(path.size() - tail.size(), tail.size(), tail) == 0) {
					snprintf(out, n, "%s", SHA_TERMS_FIXTURE);
					return true;
				}
				return false;
			}
			snprintf(out, n, "%s", it->second.c_str());
			return true;
		};
		e.reg_dword = [](void *u, const char *k, const char *v, uint32_t *out) {
			auto &m = static_cast<Machine *>(u)->dword;
			auto it = m.find(std::string(k) + "|" + v);
			if (it == m.end()) {
				return false;
			}
			*out = it->second;
			return true;
		};
		e.reg_key_exists = [](void *u, const char *k) { return static_cast<Machine *>(u)->keys.count(k) > 0; };
		e.file_exists = [](void *u, const char *p) { return static_cast<Machine *>(u)->files.count(p) > 0; };
		e.service_exists = [](void *u, const char *s) {
			return static_cast<Machine *>(u)->services.count(s) > 0;
		};
		e.service_absent = [](void *u, const char *s) {
			auto *mm = static_cast<Machine *>(u);
			return mm->services_readable && mm->services.count(s) == 0;
		};
		e.edids = [](void *u, dxr_edid_id *out, int max) {
			auto &v = static_cast<Machine *>(u)->edids;
			int n = 0;
			for (; n < max && n < (int)v.size(); n++) {
				out[n] = v[n];
			}
			return n;
		};
		e.usb = [](void *u, dxr_usb_id *out, int max) {
			auto &v = static_cast<Machine *>(u)->usb;
			int n = 0;
			for (; n < max && n < (int)v.size(); n++) {
				out[n] = v[n];
			}
			return n;
		};
		e.receipt = [](void *u, const char *id, dxr_receipt *out) {
			auto &m = static_cast<Machine *>(u)->receipts;
			auto it = m.find(id);
			if (it == m.end()) {
				return false;
			}
			*out = it->second;
			return true;
		};
		e.pkg_version = [](void *u, const char *pkg, char *out, size_t n) {
			auto &m = static_cast<Machine *>(u)->pkgs;
			auto it = m.find(pkg);
			if (it == m.end()) {
				return false;
			}
			snprintf(out, n, "%s", it->second.c_str());
			return true;
		};
		e.cached_bytes = [](void *u, const char *sha, const char *, uint64_t) -> uint64_t {
			auto &m = static_cast<Machine *>(u)->cached;
			auto it = m.find(sha);
			return it == m.end() ? 0 : it->second;
		};
		return e;
	}
};

const char *RT_VER = "HKLM\\Software\\DisplayXR\\Runtime\\Version";
const char *ABI_STAMP = "HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi\\RuntimeVersion";
const char *LEIA_VER = "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version";

#define SHA_RT "1111111111111111111111111111111111111111111111111111111111111111"
#define SHA_LEIA "2222222222222222222222222222222222222222222222222222222222222222"
#define SHA_BROWSER "3333333333333333333333333333333333333333333333333333333333333333"
#define SHA_ACME "4444444444444444444444444444444444444444444444444444444444444444"
#define SHA_ACME_RT "5555555555555555555555555555555555555555555555555555555555555555"
#define SHA_HANDS "6666666666666666666666666666666666666666666666666666666666666666"
#define SHA_OPEN "7777777777777777777777777777777777777777777777777777777777777777"

// The three first-party components as scripts/gen_catalog.py writes schema 1.
const char *V1 = R"json({
 "schema": 1, "serial": 100, "generated": "2026-11-10T00:00:00Z", "expires": "2026-12-10T00:00:00Z",
 "channel": "stable", "signers": { "windows": ["Leia, Inc."] },
 "components": {
  "runtime": { "recommended": "2.70.0", "windows": {
    "version": "2.70.0", "file": "DisplayXRSetup-2.70.0.exe", "size": 50000000, "sha256": ")json" SHA_RT R"json(",
    "signer": "Leia, Inc.", "urls": ["https://example.invalid/rt.exe"], "args": ["/S", "/NOSTART"],
    "registry_version": "HKLM\\Software\\DisplayXR\\Runtime\\Version" } },
  "leia_plugin": { "recommended": "2.23.0", "kind": "display_plugin", "requires": { "runtime": ">=2.66.8" },
   "windows": { "version": "2.23.0", "file": "DisplayXRLeiaSRSetup-2.23.0.exe", "size": 30000000,
    "sha256": ")json" SHA_LEIA R"json(", "signer": "Leia, Inc.", "urls": ["https://example.invalid/leia.exe"],
    "args": ["/S"], "registry_version": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version" },
   "detect": [
    { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32" },
    { "kind": "edid", "man": 1138, "prod": 2, "confidence": "low", "note": "generic" } ] },
  "browser": { "recommended": "1.10.3", "requires": { "runtime": ">=2.62.0" }, "windows": {
    "version": "1.10.3", "file": "DisplayXR-Browser-Setup-1.10.3.exe", "size": 200000000,
    "sha256": ")json" SHA_BROWSER R"json(", "signer": "Leia, Inc.", "urls": ["https://example.invalid/b.exe"],
    "args": ["/S"], "registry_version": "HKLM\\Software\\DisplayXR\\Browser\\Version" } }
 }
})json";

// The same three as the generator derives schema 2, plus third-party items
// that exercise what schema 1 cannot say.
const char *V2 = R"json({
 "schema": 2, "serial": 100, "generated": "2026-11-10T00:00:00Z", "expires": "2026-12-10T00:00:00Z",
 "channel": "stable",
 "publishers": {
  "displayxr": { "name": "DisplayXR", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ] } },
  "acme": { "name": "Acme Displays", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Acme Displays, Inc." } ] } },
  "handco": { "name": "Handco", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Handco Ltd" } ] } },
  "nosigner": { "name": "No Signer" }
 },
 "revoked": [ { "sha256": "9999999999999999999999999999999999999999999999999999999999999999", "reason": "bad build" } ],
 "items": [
  { "id": "runtime", "class": "runtime", "name": "DisplayXR Runtime", "publisher": "displayxr", "version": "2.70.0",
    "abi": { "display_processor": { "min": 5, "max": 5 }, "conversion_provider": { "min": 1, "max": 1 } },
    "assets": { "windows-x64": { "version": "2.70.0", "file": "DisplayXRSetup-2.70.0.exe", "size": 50000000,
      "sha256": ")json" SHA_RT R"json(", "urls": ["https://example.invalid/rt.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S", "/NOSTART"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Runtime\\Version" } } } },
  { "id": "leia-sr", "aliases": ["leia_plugin"], "class": "display_processor", "registered_id": "leia-sr",
    "name": "Leia SR display processor", "publisher": "displayxr", "version": "2.23.0",
    "requires": [ { "kind": "runtime", "version": ">=2.66.8" } ],
    "assets": { "windows-x64": { "version": "2.23.0", "file": "DisplayXRLeiaSRSetup-2.23.0.exe", "size": 30000000,
      "sha256": ")json" SHA_LEIA R"json(", "urls": ["https://example.invalid/leia.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaSR\\Version" } } },
    "detect": [
     { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "DELL_8K32" },
     { "kind": "edid", "man": 1138, "prod": 2, "confidence": "low", "note": "generic" } ] },
  { "id": "browser", "class": "app", "name": "DisplayXR Browser", "publisher": "displayxr", "version": "1.10.3",
    "requires": [ { "kind": "runtime", "version": ">=2.62.0" } ],
    "assets": { "windows-x64": { "version": "1.10.3", "file": "DisplayXR-Browser-Setup-1.10.3.exe", "size": 200000000,
      "sha256": ")json" SHA_BROWSER R"json(", "urls": ["https://example.invalid/b.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Browser\\Version" } } } },
  { "id": "open-conversion", "class": "conversion_provider", "registered_id": "open-conversion",
    "name": "Open conversion", "summary": "2D to 3D conversion with open models.", "recommended": true,
    "publisher": "displayxr", "version": "0.1.1",
    "abi": { "conversion_provider": { "min": 1, "max": 1 } }, "runtime": { "min": "2.45.0" },
    "assets": { "windows-x64": { "version": "0.1.1", "file": "OpenConv-0.1.1.exe", "size": 12000000,
      "sha256": ")json" SHA_OPEN R"json(", "urls": ["https://example.invalid/open.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registration_row" },
      "uninstall": { "kind": "registry_command", "path": "HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\UninstallString", "args": ["/S"] } } } },
  { "id": "acme.depth-pro", "class": "conversion_provider", "registered_id": "acme-depth-pro",
    "name": "Acme Depth Pro", "publisher": "acme", "tier": "verified", "version": "1.4.0",
    "abi": { "conversion_provider": { "min": 1, "max": 1 } }, "runtime": { "min": "2.60.0" },
    "requires": [
     { "kind": "runtime", "version": ">=2.60.0" },
     { "kind": "item", "id": "open-conversion", "version": ">=0.1.0" },
     { "kind": "external", "name": "Acme Depth Runtime", "min_version": "3.2",
       "detect": [ { "kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\Acme\\DepthRuntime", "value": "Version", "min": "3.2" } ],
       "info_url": "https://acme.example/depth-runtime",
       "terms_url": "https://example.invalid/acme-rt-EULA.txt",
       "terms_sha256": ")json" SHA_TERMS_FIXTURE R"json(", "terms_size": 1234,
       "asset": { "windows-x64": { "version": "3.2.1", "file": "AcmeDepthRuntimeSetup-3.2.1.exe", "size": 20000000,
         "sha256": ")json" SHA_ACME_RT R"json(", "urls": ["https://example.invalid/acme-rt.exe"],
         "signature": { "kind": "authenticode", "signer": "Acme Displays, Inc." },
         "installer": { "kind": "exe", "args": ["/quiet"], "scope": "machine", "elevation": "required" } } } } ],
    "assets": { "windows-x64": { "version": "1.4.0", "file": "AcmeDepthProSetup-1.4.0.exe", "size": 18000000,
      "sha256": ")json" SHA_ACME R"json(", "urls": ["https://example.invalid/acme.exe"],
      "signature": { "kind": "authenticode", "signer": "Acme Displays, Inc." },
      "installer": { "kind": "exe", "args": ["/quiet"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registration_row" } } } },
  { "id": "handco.hands", "class": "input_provider", "registered_id": "handco-hands", "name": "Handco Hands",
    "publisher": "handco", "tier": "listed", "version": "0.3.0",
    "abi": { "input_provider": { "min": 1, "max": 1 } }, "runtime": { "min": "2.60.0", "max": "2.69.99" },
    "requires": [
     { "kind": "runtime", "version": ">=2.60.0" },
     { "kind": "external", "name": "Handco Tracking Service",
       "detect": [ { "kind": "registry_key_exists", "key": "HKLM\\SOFTWARE\\Handco\\TrackingService" },
                   { "kind": "service_exists", "name": "HandcoTracking" } ],
       "info_url": "https://handco.example/tracking-service" } ],
    "assets": { "windows-x64": { "version": "0.3.0", "file": "HandcoHandsSetup-0.3.0.exe", "size": 2000000,
      "sha256": ")json" SHA_HANDS R"json(", "urls": ["https://example.invalid/hands.exe"],
      "signature": { "kind": "authenticode", "signer": "Handco Ltd" },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registration_row" } } } },
  { "id": "acme.viewer", "class": "app", "name": "Acme Viewer", "publisher": "acme", "version": "3.0.0",
    "assets": { "windows-x64": { "listing": { "url": "https://acme.example/viewer" } } } },
  { "id": "future.thing", "class": "hologram_projector", "name": "From the future", "publisher": "acme", "version": "1.0.0" }
 ]
})json";

struct Cat
{
	dxr_catalog c;
	explicit Cat(const char *body, time_t now = NOW)
	{
		char err[128] = {0};
		rc = dxr_catalog_parse(body, strlen(body), now, &c, err, sizeof(err));
		error = err;
	}
	~Cat()
	{
		dxr_catalog_free(&c);
	}
	int rc;
	std::string error;
};

/*!
 * A plan on the heap. A dxr_plan is large (tens of KiB), and a test case holds
 * several: on the stack they overflow the 1 MiB Windows default (MSVC gives
 * every SECTION's locals their own room in one frame). Kept until the process
 * ends.
 */
dxr_plan &
fresh_plan()
{
	static std::vector<std::unique_ptr<dxr_plan>> pool;
	pool.push_back(std::make_unique<dxr_plan>());
	return *pool.back();
}

dxr_plan &
plan(
    Cat &cat, Machine &m, const char *x, dxr_plan_mode mode, const char *min_runtime = nullptr, bool no_runtime = false)
{
	dxr_plan &p = fresh_plan();
	dxr_env e = m.env();
	dxr_plan_opts opts = {no_runtime};
	dxr_make_plan(&cat.c, &e, x, min_runtime, mode, &opts, &p);
	return p;
}

dxr_plan &
default_plan(Cat &cat, Machine &m, bool no_runtime = false)
{
	dxr_plan &p = fresh_plan();
	dxr_env e = m.env();
	dxr_plan_opts opts = {no_runtime};
	dxr_make_default_plan(&cat.c, &e, &opts, &p);
	return p;
}

// One row of `list --json`, by id. The array stays owned by the caller.
const cJSON *
row(const cJSON *arr, const char *id)
{
	const cJSON *x;
	cJSON_ArrayForEach(x, arr)
	{
		if (strcmp(cJSON_GetObjectItem(x, "id")->valuestring, id) == 0) {
			return x;
		}
	}
	return nullptr;
}

std::string
json(const dxr_plan &p)
{
	char *s = dxr_plan_json(&p);
	std::string out = s;
	cJSON_free(s);
	return out;
}

std::string
text(const dxr_plan &p)
{
	FILE *f = tmpfile();
	REQUIRE(f != nullptr);
	dxr_plan_text(&p, f);
	long n = ftell(f);
	rewind(f);
	std::string out((size_t)n, '\0');
	REQUIRE(fread(&out[0], 1, (size_t)n, f) == (size_t)n);
	fclose(f);
	return out;
}

const dxr_step *
step(const dxr_plan &p, const char *id, dxr_step_kind kind = DXR_STEP_ITEM)
{
	for (int i = 0; i < p.n; i++) {
		if (p.steps[i].kind == kind && strcmp(p.steps[i].id, id) == 0) {
			return &p.steps[i];
		}
	}
	return nullptr;
}

int
index_of(const dxr_plan &p, const char *component)
{
	for (int i = 0; i < p.n; i++) {
		if (strcmp(p.steps[i].component, component) == 0) {
			return i;
		}
	}
	return -1;
}

dxr_receipt
receipt(const char *id, const char *version, const char *sha, const char *requires_ids = "")
{
	dxr_receipt r = {};
	snprintf(r.id, sizeof(r.id), "%s", id);
	snprintf(r.version, sizeof(r.version), "%s", version);
	snprintf(r.sha256, sizeof(r.sha256), "%s", sha);
	snprintf(r.requires_ids, sizeof(r.requires_ids), "%s", requires_ids);
	snprintf(r.uninstall, sizeof(r.uninstall), "\"C:\\x\\uninstall.exe\" /S");
	return r;
}

/*
 * The scan the DisplayXR Browser installer runs over `plan --json`
 * (PlanSummary in its .nsi): from each `"component":"` to the first `}`,
 * read state / target / size. Reproduced here so a shape change that breaks
 * a deployed installer breaks this test first.
 */
struct Scanned
{
	std::string component, state, target;
	long long size = -1;
};

std::string
field(const std::string &obj, const std::string &key)
{
	size_t at = obj.find(key);
	if (at == std::string::npos) {
		return "";
	}
	at += key.size();
	return obj.substr(at, obj.find('"', at) - at);
}

std::vector<Scanned>
installer_scan(const std::string &js)
{
	std::vector<Scanned> out;
	size_t at = 0;
	while ((at = js.find("\"component\":\"", at)) != std::string::npos) {
		std::string obj = js.substr(at, js.find('}', at) - at);
		Scanned s;
		s.component = field(obj, "\"component\":\"");
		s.state = field(obj, "\"state\":\"");
		s.target = field(obj, "\"target\":\"");
		size_t sz = obj.find("\"size\":");
		if (sz != std::string::npos) {
			s.size = atoll(obj.c_str() + sz + 7);
		}
		out.push_back(s);
		at += 13;
	}
	return out;
}

} // namespace

TEST_CASE("catalog: both schemas parse, an unknown or expired one is offline")
{
	Cat v1(V1), v2(V2);
	REQUIRE(v1.rc == DXR_GET_OK);
	REQUIRE(v2.rc == DXR_GET_OK);
	CHECK(v1.c.schema == 1);
	CHECK(v2.c.schema == 2);
	CHECK(v1.c.serial == 100);
	// The document as fetched is kept for `dxr-get catalog`; the model is schema-2 shaped.
	CHECK(cJSON_GetObjectItemCaseSensitive(v1.c.doc, "components") != nullptr);
	CHECK(cJSON_GetObjectItemCaseSensitive(v1.c.model, "items") != nullptr);

	Cat expired(V2, NOW + 90 * 86400);
	CHECK(expired.rc == DXR_GET_OFFLINE);
	CHECK(expired.error.find("expired") != std::string::npos);

	Cat schema3(R"({"schema":3,"expires":"2030-01-01T00:00:00Z","items":[],"publishers":{}})");
	CHECK(schema3.rc == DXR_GET_OFFLINE);
	Cat garbage("<html>captive portal</html>");
	CHECK(garbage.rc == DXR_GET_OFFLINE);
	Cat no_items(R"({"schema":2,"expires":"2030-01-01T00:00:00Z"})");
	CHECK(no_items.rc == DXR_GET_OFFLINE);
}

TEST_CASE("catalog: dates and versions")
{
	CHECK(dxr_parse_utc("1970-01-01T00:00:00Z") == 0);
	CHECK(dxr_parse_utc("2026-11-17T01:12:14Z") == 1794877934); // the spec's serial for that instant
	CHECK(dxr_parse_utc("2024-02-29T12:00:00Z") == 1709208000);
	CHECK(dxr_parse_utc("not a date") == 0);
	CHECK(dxr_vercmp("2.69.3", "2.70.0") < 0);
	CHECK(dxr_vercmp("2.70", "2.70.0") == 0);
	CHECK(dxr_vercmp("2.70.0-3-gabc", "2.70.0") == 0);
	CHECK(dxr_vercmp("10.0", "9.9") > 0);
	CHECK(std::string(dxr_floor_of(">=2.62.0")) == "2.62.0");
}

TEST_CASE("names: schema-1 names keep resolving under schema 2")
{
	Cat v1(V1), v2(V2);
	for (Cat *c : {&v1, &v2}) {
		const cJSON *leia = dxr_item_find(&c->c, "leia_plugin");
		REQUIRE(leia != nullptr);
		CHECK(dxr_item_find(&c->c, "leia-sr") == leia);
		CHECK(std::string(dxr_item_id(leia)) == "leia-sr");
		CHECK(std::string(dxr_item_legacy_name(leia)) == "leia_plugin");
		CHECK(dxr_item_find(&c->c, "runtime") == dxr_runtime_item(&c->c));
		CHECK(dxr_item_find(&c->c, "browser") != nullptr);
		CHECK(dxr_item_find(&c->c, "nope") == nullptr);
	}
	// An item of a class this build does not know is skipped, not guessed at.
	CHECK(dxr_item_find(&v2.c, "future.thing") == nullptr);
	// A listing-only asset is nothing to install.
	CHECK(dxr_item_asset(dxr_item_find(&v2.c, "acme.viewer")) == nullptr);
}

TEST_CASE("ensure-for browser: same plan from schema 1 and schema 2")
{
	for (const char *body : {V1, V2}) {
		Cat cat(body);
		Machine m; // nothing installed, no Leia display
		dxr_plan &p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
		REQUIRE(p.n == 1);
		CHECK(std::string(p.steps[0].component) == "runtime");
		CHECK(p.steps[0].state == DXR_ST_MISSING);
		CHECK(std::string(p.steps[0].required) == ">=2.62.0");
		CHECK(std::string(p.steps[0].target) == "2.70.0");
		CHECK(p.gate == DXR_GET_OK);
		CHECK(p.todo == 1);
		CHECK(p.total_size == 50000000);

		// --min-runtime replaces the catalog's floor for X.
		m.sz[RT_VER] = "2.65.0";
		CHECK(plan(cat, m, "browser", DXR_PLAN_ENSURE).steps[0].state == DXR_ST_OK);
		dxr_plan &p2 = plan(cat, m, "browser", DXR_PLAN_ENSURE, "2.68.0");
		CHECK(p2.steps[0].state == DXR_ST_TOO_OLD);
		CHECK(std::string(p2.steps[0].required) == ">=2.68.0");

		// A floor the catalog's runtime cannot satisfy: not fetchable (exit 40), as before.
		dxr_plan &p3 = plan(cat, m, "browser", DXR_PLAN_ENSURE, "2.99.0");
		CHECK(p3.steps[0].state == DXR_ST_NOT_FETCHABLE);
		CHECK(p3.gate == DXR_GET_NOT_FETCHABLE);
		CHECK(p3.todo == 0);
	}
}

TEST_CASE("ensure-for: a hardware item installs on high-confidence evidence only, and follows the runtime")
{
	for (const char *body : {V1, V2}) {
		Cat cat(body);
		Machine m;
		m.sz[RT_VER] = "2.64.0";

		// Low confidence: reported by detect, never planned.
		m.edids = {{1138, 2}};
		CHECK(plan(cat, m, "browser", DXR_PLAN_ENSURE).n == 1);

		// High confidence: the plug-in is wanted and its own floor joins the runtime's.
		m.edids = {{44048, 16711}};
		dxr_plan &p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
		REQUIRE(p.n == 2);
		CHECK(std::string(p.steps[0].component) == "runtime");
		CHECK(p.steps[0].state == DXR_ST_TOO_OLD); // 2.64.0 < the plug-in's 2.66.8
		CHECK(std::string(p.steps[0].required) == ">=2.66.8");
		CHECK(std::string(p.steps[1].component) == "leia_plugin");
		CHECK(std::string(p.steps[1].id) == "leia-sr");
		CHECK(p.steps[1].state == DXR_ST_MISSING);
		CHECK(std::string(p.steps[1].reason).find("DELL_8K32") != std::string::npos);
		CHECK(p.total_size == 80000000);

		// Runtime moves and an older plug-in is present: it is brought to the matched pin.
		m.sz[LEIA_VER] = "2.20.0";
		p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
		CHECK(p.steps[1].state == DXR_ST_TOO_OLD);

		// Runtime stays: the older plug-in is left alone (this is not an updater).
		m.sz[RT_VER] = "2.70.0";
		p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
		CHECK(p.steps[0].state == DXR_ST_OK);
		CHECK(p.steps[1].state == DXR_ST_OK);
		CHECK(p.todo == 0);

		// ensure-for the plug-in itself never plans the plug-in.
		p = plan(cat, m, "leia_plugin", DXR_PLAN_ENSURE);
		REQUIRE(p.n == 1);
		CHECK(std::string(p.steps[0].component) == "runtime");

		// ensure-for runtime: no runtime step, the detected plug-in only when absent.
		m.sz.erase(LEIA_VER);
		p = plan(cat, m, "runtime", DXR_PLAN_ENSURE);
		REQUIRE(p.n == 1);
		CHECK(std::string(p.steps[0].component) == "leia_plugin");
		CHECK(p.steps[0].state == DXR_ST_MISSING);
	}
}

TEST_CASE("plan JSON: the flat shape deployed installers scan")
{
	Cat cat(V2);
	Machine m;
	m.edids = {{44048, 16711}};
	dxr_plan &p = plan(cat, m, "browser", DXR_PLAN_ENSURE, "2.62.0");
	std::string js = json(p);
	INFO(js);
	std::vector<Scanned> s = installer_scan(js);
	REQUIRE(s.size() == 2);
	CHECK(s[0].component == "runtime");
	CHECK(s[0].state == "missing");
	CHECK(s[0].target == "2.70.0");
	CHECK(s[0].size == 50000000);
	CHECK(s[1].component == "leia_plugin");
	CHECK(s[1].state == "missing");
	CHECK(s[1].target == "2.23.0");
	CHECK(s[1].size == 30000000);

	// It is JSON, the schema-1 fields are there, and no action nests anything.
	cJSON *o = cJSON_Parse(js.c_str());
	REQUIRE(o != nullptr);
	CHECK(std::string(cJSON_GetObjectItem(o, "for")->valuestring) == "browser");
	CHECK(cJSON_GetObjectItem(o, "total_size")->valuedouble == 80000000);
	const cJSON *a;
	cJSON_ArrayForEach(a, cJSON_GetObjectItem(o, "actions"))
	{
		CHECK(std::string(a->child->string) == "component");
		const cJSON *f;
		cJSON_ArrayForEach(f, a)
		{
			CHECK_FALSE(cJSON_IsObject(f));
			CHECK_FALSE(cJSON_IsArray(f));
		}
		CHECK(cJSON_IsNull(cJSON_GetObjectItem(a, "installed")));
		CHECK(std::string(cJSON_GetObjectItem(a, "action")->valuestring) == "install");
	}
	cJSON_Delete(o);
}

TEST_CASE("skip-if-current: an item at the catalog's version is not downloaded")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.70.0";
	dxr_plan &p = plan(cat, m, "runtime", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 1);
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK(p.steps[0].current);
	CHECK(p.steps[0].hash_match == -1); // no receipt: the hash is not known
	CHECK(p.todo == 0);
	CHECK(p.total_download == 0);
	CHECK(text(p).find("is the catalog's version -> not downloaded") != std::string::npos);
	CHECK(text(p).find("Nothing to install.") != std::string::npos);
	std::string js = json(p);
	CHECK(js.find("\"action\":\"none\"") != std::string::npos);
	CHECK(js.find("\"current\":true") != std::string::npos);
	CHECK(js.find("\"download\":0") != std::string::npos);

	// With a receipt the hash is compared too.
	m.receipts["runtime"] = receipt("runtime", "2.70.0", SHA_RT);
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].hash_match == 1);
	CHECK(p.todo == 0);
	CHECK(json(p).find("\"hash_match\":true") != std::string::npos);

	// Same version, another build than the one installed: an explicit install re-installs it...
	m.receipts["runtime"] = receipt("runtime", "2.70.0", SHA_LEIA);
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].state == DXR_ST_TOO_OLD);
	CHECK(p.steps[0].rebuild);
	CHECK(json(p).find("\"action\":\"reinstall\"") != std::string::npos);
	// ...but ensure-for, which is not an updater, leaves it.
	p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
	CHECK(p.steps[0].state == DXR_ST_OK);

	// Newer than the catalog: never downgraded.
	m.receipts.clear();
	m.sz[RT_VER] = "2.71.0";
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK_FALSE(p.steps[0].current);
	CHECK(p.todo == 0);

	// Older: upgraded, and what the download cache already holds is not fetched again.
	m.sz[RT_VER] = "2.60.0";
	m.cached[SHA_RT] = 20000000;
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].state == DXR_ST_TOO_OLD);
	CHECK(p.total_size == 50000000);
	CHECK(p.total_download == 30000000);
	CHECK(text(p).find("Already downloaded: 19.1 MB") != std::string::npos);
}

TEST_CASE("requires: prerequisites first, an external prerequisite's asset before its item, total size up front")
{
	Cat cat(V2);
	Machine m; // bare machine
	dxr_plan &p = plan(cat, m, "acme.depth-pro", DXR_PLAN_INSTALL);
	INFO(text(p));
	REQUIRE(p.n == 4);
	CHECK(std::string(p.steps[0].component) == "runtime");
	CHECK(std::string(p.steps[0].required) == ">=2.60.0");
	CHECK(std::string(p.steps[1].component) == "open-conversion");
	CHECK(std::string(p.steps[1].required) == ">=0.1.0");
	CHECK(p.steps[2].kind == DXR_STEP_EXTERNAL);
	CHECK(std::string(p.steps[2].component) == "Acme Depth Runtime");
	CHECK(std::string(p.steps[2].target) == "3.2.1");
	CHECK(std::string(p.steps[3].component) == "acme.depth-pro");
	CHECK(p.steps[3].is_target);
	for (int i = 0; i < 4; i++) {
		CHECK(p.steps[i].state == DXR_ST_MISSING);
	}
	CHECK(p.gate == DXR_GET_OK);
	CHECK(p.todo == 4);
	CHECK(p.total_size == 50000000 + 12000000 + 20000000 + 18000000);
	CHECK(text(p).find("Total download: 95.4 MB") != std::string::npos);
	REQUIRE(p.n_prereqs == 1);
	CHECK_FALSE(p.prereqs[0].met);
	CHECK(p.prereqs[0].installable);

	// Prerequisites that are present are left alone; an external one is never upgraded.
	m.sz[RT_VER] = "2.70.0";
	m.sz["HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version"] = "0.1.0";
	m.sz["HKLM\\SOFTWARE\\Acme\\DepthRuntime\\Version"] = "3.2";
	p = plan(cat, m, "acme.depth-pro", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 3); // no external step: it is present
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK(p.steps[1].state == DXR_ST_OK); // 0.1.0 satisfies >=0.1.0; not updated to 0.1.1
	CHECK(p.steps[2].state == DXR_ST_MISSING);
	CHECK(p.todo == 1);
	CHECK(p.total_size == 18000000);
	CHECK(p.prereqs[0].met);
	CHECK(text(p).find("Prerequisite present: Acme Depth Runtime") != std::string::npos);

	// Too old an external runtime is "absent" to its detect rule: installed first.
	m.sz["HKLM\\SOFTWARE\\Acme\\DepthRuntime\\Version"] = "3.1";
	p = plan(cat, m, "acme.depth-pro", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 4);
	CHECK(index_of(p, "Acme Depth Runtime") < index_of(p, "acme.depth-pro"));

	// A prerequisite item below its floor is upgraded first.
	m.sz["HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version"] = "0.0.9";
	p = plan(cat, m, "acme.depth-pro", DXR_PLAN_INSTALL);
	CHECK(step(p, "open-conversion")->state == DXR_ST_TOO_OLD);

	// `ensure-for X` installs X's prerequisites (and its external asset), never X.
	p = plan(cat, m, "acme.depth-pro", DXR_PLAN_ENSURE);
	CHECK(index_of(p, "acme.depth-pro") == -1);
	CHECK(index_of(p, "open-conversion") >= 0);
	CHECK(index_of(p, "Acme Depth Runtime") >= 0);
}

TEST_CASE("requires: a detection-only external prerequisite is reported, never installed")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.69.0";
	dxr_plan &p = plan(cat, m, "handco.hands", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 2);
	CHECK(p.steps[1].state == DXR_ST_MISSING); // the item still installs
	CHECK(p.gate == DXR_GET_OK);
	REQUIRE(p.n_prereqs == 1);
	CHECK_FALSE(p.prereqs[0].met);
	CHECK_FALSE(p.prereqs[0].installable);
	CHECK(text(p).find("Prerequisite MISSING: Handco Tracking Service") != std::string::npos);
	CHECK(text(p).find("https://handco.example/tracking-service") != std::string::npos);
	CHECK(json(p).find("\"met\":false") != std::string::npos);

	// Either detector satisfies it: the registry key, or the installed service.
	m.services.insert("HandcoTracking");
	CHECK(plan(cat, m, "handco.hands", DXR_PLAN_INSTALL).prereqs[0].met);
	m.services.clear();
	m.keys.insert("HKLM\\SOFTWARE\\Handco\\TrackingService");
	CHECK(plan(cat, m, "handco.hands", DXR_PLAN_INSTALL).prereqs[0].met);
}

TEST_CASE("requires: an unknown item or a cycle fails the plan instead of looping")
{
	Cat cat(R"json({
 "schema": 2, "serial": 1, "expires": "2026-12-10T00:00:00Z", "publishers": { "p": { "name": "P" } },
 "items": [
  { "id": "a", "class": "app", "publisher": "p", "version": "1.0.0", "requires": [ { "kind": "item", "id": "b" } ] },
  { "id": "b", "class": "app", "publisher": "p", "version": "1.0.0", "requires": [ { "kind": "item", "id": "a" } ] },
  { "id": "c", "class": "app", "publisher": "p", "version": "1.0.0", "requires": [ { "kind": "item", "id": "ghost" } ] }
 ]
})json");
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	dxr_plan &p = plan(cat, m, "a", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
	CHECK(std::string(p.gate_reason).find("cycle") != std::string::npos);
	p = plan(cat, m, "c", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
	CHECK(std::string(p.gate_reason).find("ghost") != std::string::npos);
	p = plan(cat, m, "nope", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
	// An installer may ask for an item the catalog does not list yet (the Leia
	// plug-in's runs `install leia_conversion --yes`) and reads exit 40 as "not
	// in the catalog yet". Both schemas answer that way, and nothing is planned.
	Cat v1(V1), v2(V2);
	for (Cat *c : {&v1, &v2}) {
		p = plan(*c, m, "leia_conversion", DXR_PLAN_INSTALL);
		CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
		CHECK(p.n == 0);
		CHECK(p.todo == 0);
	}
}

TEST_CASE("gating: the runtime range")
{
	Cat cat(V2);
	Machine m;

	// Inside [2.60.0, 2.69.99]: fine.
	m.sz[RT_VER] = "2.69.3";
	dxr_plan &p = plan(cat, m, "handco.hands", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "handco.hands")->state == DXR_ST_MISSING);

	// Above the maximum: refused with its own code, and nothing is planned for it.
	m.sz[RT_VER] = "2.70.0";
	p = plan(cat, m, "handco.hands", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(step(p, "handco.hands")->state == DXR_ST_INCOMPATIBLE);
	CHECK(p.todo == 0);
	CHECK(std::string(p.gate_reason).find("2.69.99") != std::string::npos);
	CHECK(std::string(p.gate_reason).find("2.70.0") != std::string::npos);
	CHECK(text(p).find("Not compatible:") != std::string::npos);
	CHECK(json(p).find("\"gate\":41") != std::string::npos);
	CHECK(json(p).find("\"state\":\"incompatible\"") != std::string::npos);

	// No runtime: the plan would install the catalog's 2.70.0, which is above the
	// maximum. The runtime is never downgraded (or held back) to fit.
	m.sz.erase(RT_VER);
	p = plan(cat, m, "handco.hands", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(std::string(p.gate_reason).find("would get 2.70.0") != std::string::npos);

	// Below an item's `runtime.min` that the catalog's runtime cannot reach: 41, not 40.
	Cat far(R"json({
 "schema": 2, "serial": 1, "expires": "2026-12-10T00:00:00Z", "publishers": { "p": { "name": "P" } },
 "items": [
  { "id": "runtime", "class": "runtime", "publisher": "p", "version": "2.70.0" },
  { "id": "next", "class": "app", "publisher": "p", "version": "1.0.0", "runtime": { "min": "3.0.0" } }
 ]
})json");
	m.sz[RT_VER] = "2.70.0";
	p = plan(far, m, "next", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(std::string(p.gate_reason).find("3.0.0") != std::string::npos);
	// The same refusal reaches an installer that calls ensure-for for it.
	p = plan(far, m, "next", DXR_PLAN_ENSURE);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);

	// A detected hardware item that is out of range is skipped; it does not fail X.
	Cat hw(R"json({
 "schema": 2, "serial": 1, "expires": "2026-12-10T00:00:00Z", "publishers": { "p": { "name": "P" } },
 "items": [
  { "id": "runtime", "class": "runtime", "publisher": "p", "version": "2.70.0" },
  { "id": "x", "class": "app", "publisher": "p", "version": "1.0.0" },
  { "id": "old-dp", "class": "display_processor", "registered_id": "old-dp", "publisher": "p", "version": "1.0.0",
    "runtime": { "max": "2.50.0" }, "detect": [ { "kind": "file_exists", "path": "C:\\Panel\\present.bin", "confidence": "high" } ] }
 ]
})json");
	m.files.insert("C:\\Panel\\present.bin");
	p = plan(hw, m, "x", DXR_PLAN_ENSURE);
	CHECK(p.gate == DXR_GET_OK);
	REQUIRE(step(p, "old-dp") != nullptr);
	CHECK(step(p, "old-dp")->state == DXR_ST_INCOMPATIBLE);
	CHECK(p.todo == 0);
}

TEST_CASE("gating: the class ABI")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.69.0";

	// The installed runtime does not publish its ABI: not checked, not refused, and said so.
	dxr_plan &p = plan(cat, m, "open-conversion", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(std::string(step(p, "open-conversion")->reason).find("ABI not checked") != std::string::npos);

	// Abi values with no stamp saying which runtime wrote them are not trusted.
	m.dword["HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi|conversion_provider"] = 2;
	p = plan(cat, m, "open-conversion", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(std::string(step(p, "open-conversion")->reason).find("ABI not checked") != std::string::npos);

	// It publishes a matching major, stamped with the installed version: fine.
	m.sz[ABI_STAMP] = "2.69.0";
	m.dword["HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi|conversion_provider"] = 1;
	p = plan(cat, m, "open-conversion", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(std::string(step(p, "open-conversion")->reason).find("ABI not checked") == std::string::npos);

	// It publishes another major: the loader would reject the plug-in, so it is not installed.
	m.dword["HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi|conversion_provider"] = 2;
	p = plan(cat, m, "open-conversion", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(step(p, "open-conversion")->state == DXR_ST_INCOMPATIBLE);
	CHECK(std::string(p.gate_reason).find("conversion_provider ABI 1") != std::string::npos);
	CHECK(p.todo == 0);

	// An older runtime was installed over the one that wrote the values (it does
	// not know the key and leaves it behind): the stamp no longer names the
	// installed version, so the stale values are ignored -- not checked, not refused.
	m.sz[RT_VER] = "2.68.0";
	p = plan(cat, m, "open-conversion", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "open-conversion")->state == DXR_ST_MISSING);
	CHECK(std::string(step(p, "open-conversion")->reason).find("ABI not checked") != std::string::npos);
	// The same holds for `list`.
	{
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, false);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(row(all, "open-conversion"), "compatible")));
		cJSON_Delete(all);
	}
	// Re-installing the runtime that wrote them makes them count again.
	m.sz[RT_VER] = "2.69.0";
	CHECK(plan(cat, m, "open-conversion", DXR_PLAN_INSTALL).gate == DXR_GET_INCOMPATIBLE);

	// The runtime is being replaced in this plan: the installed runtime's ABI no
	// longer matters, the catalog's runtime item says what the new one implements.
	m.sz[RT_VER] = "2.50.0";
	p = plan(cat, m, "acme.depth-pro", DXR_PLAN_INSTALL); // floor 2.60.0 -> runtime moves to 2.70.0
	CHECK(step(p, "runtime")->state == DXR_ST_TOO_OLD);
	CHECK(p.gate == DXR_GET_OK); // 2.70.0 implements conversion_provider 1
}

TEST_CASE("trust: every asset is signed by a signer delegated to its own publisher")
{
	Cat cat(V2);
	char why[256];
	const cJSON *acme = dxr_item_find(&cat.c, "acme.depth-pro");
	const cJSON *asset = dxr_item_asset(acme);
	REQUIRE(asset != nullptr);

	// The catalog side alone, then with the certificate subject the file really carries.
	CHECK(dxr_asset_check(&cat.c, acme, asset, nullptr, why, sizeof(why)) == DXR_GET_OK);
	CHECK(dxr_asset_check(&cat.c, acme, asset, "Acme Displays, Inc.", why, sizeof(why)) == DXR_GET_OK);
	CHECK(dxr_asset_check(&cat.c, acme, asset, "Leia, Inc.", why, sizeof(why)) == DXR_GET_VERIFY);
	CHECK(dxr_asset_check(&cat.c, acme, asset, "Acme Displays, Inc", why, sizeof(why)) == DXR_GET_VERIFY);

	// Another publisher's signer cannot vouch for this item, even a first-party one.
	cJSON *copy = cJSON_Duplicate(asset, 1);
	cJSON_ReplaceItemInObject(cJSON_GetObjectItem(copy, "signature"), "signer", cJSON_CreateString("Leia, Inc."));
	CHECK(dxr_asset_check(&cat.c, acme, copy, "Leia, Inc.", why, sizeof(why)) == DXR_GET_VERIFY);
	CHECK(std::string(why).find("not delegated to publisher \"acme\"") != std::string::npos);

	// No signature: nothing installable. There is no hash-pinned-only form.
	cJSON_DeleteItemFromObject(copy, "signature");
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_NOT_FETCHABLE);
	CHECK(std::string(why).find("not signed") != std::string::npos);

	// An unknown signature kind is refused, not skipped.
	cJSON *sig = cJSON_AddObjectToObject(copy, "signature");
	cJSON_AddStringToObject(sig, "kind", "ed25519");
	cJSON_AddStringToObject(sig, "key_id", "1a2b3c4d");
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_VERIFY);
	cJSON_Delete(copy);

	// A revoked digest is refused whoever signed it.
	copy = cJSON_Duplicate(asset, 1);
	cJSON_ReplaceItemInObject(
	    copy, "sha256", cJSON_CreateString("9999999999999999999999999999999999999999999999999999999999999999"));
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_VERIFY);
	CHECK(std::string(why).find("revoked: bad build") != std::string::npos);
	cJSON_Delete(copy);

	// Malformed entries: a path in the file name, a plain-http URL, an installer kind this build does not run.
	copy = cJSON_Duplicate(asset, 1);
	cJSON_ReplaceItemInObject(copy, "file", cJSON_CreateString("..\\evil.exe"));
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_NOT_FETCHABLE);
	cJSON_Delete(copy);
	copy = cJSON_Duplicate(asset, 1);
	cJSON_ReplaceItemInObject(copy, "urls", cJSON_Parse("[\"http://example.invalid/a.exe\"]"));
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_NOT_FETCHABLE);
	cJSON_Delete(copy);
	copy = cJSON_Duplicate(asset, 1);
	cJSON_ReplaceItemInObject(cJSON_GetObjectItem(copy, "installer"), "kind", cJSON_CreateString("msi"));
	CHECK(dxr_asset_check(&cat.c, acme, copy, nullptr, why, sizeof(why)) == DXR_GET_NOT_FETCHABLE);
	cJSON_Delete(copy);

	// The external prerequisite's asset is held to the same rule, against the ITEM's publisher.
	const cJSON *ext = cJSON_GetArrayItem(cJSON_GetObjectItem(acme, "requires"), 2);
	const cJSON *ext_asset = cJSON_GetObjectItem(cJSON_GetObjectItem(ext, "asset"), "windows-x64");
	CHECK(dxr_asset_check(&cat.c, acme, ext_asset, "Acme Displays, Inc.", why, sizeof(why)) == DXR_GET_OK);
	CHECK(dxr_asset_check(&cat.c, acme, ext_asset, "Handco Ltd", why, sizeof(why)) == DXR_GET_VERIFY);

	// Schema 1: the compiled-in signer list is the delegation.
	Cat v1(V1);
	const cJSON *rt = dxr_runtime_item(&v1.c);
	CHECK(dxr_asset_check(&v1.c, rt, dxr_item_asset(rt), "Leia, Inc.", why, sizeof(why)) == DXR_GET_OK);
	copy = cJSON_Duplicate(dxr_item_asset(rt), 1);
	cJSON_ReplaceItemInObject(cJSON_GetObjectItem(copy, "signature"), "signer", cJSON_CreateString("Mallory LLC"));
	CHECK(dxr_asset_check(&v1.c, rt, copy, "Mallory LLC", why, sizeof(why)) == DXR_GET_VERIFY);
	cJSON_Delete(copy);
}

TEST_CASE("trust: an unsigned or undelegated asset is not planned")
{
	Cat cat(R"json({
 "schema": 2, "serial": 1, "expires": "2026-12-10T00:00:00Z",
 "publishers": { "nosigner": { "name": "No Signer" } },
 "items": [
  { "id": "unsigned", "class": "app", "publisher": "nosigner", "version": "1.0.0",
    "assets": { "windows-x64": { "version": "1.0.0", "file": "a.exe", "size": 10,
      "sha256": ")json" SHA_ACME R"json(", "urls": ["https://example.invalid/a.exe"],
      "installer": { "kind": "exe", "args": [], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\X\\Version" } } } },
  { "id": "undelegated", "class": "app", "publisher": "nosigner", "version": "1.0.0",
    "assets": { "windows-x64": { "version": "1.0.0", "file": "b.exe", "size": 10,
      "sha256": ")json" SHA_ACME R"json(", "urls": ["https://example.invalid/b.exe"],
      "signature": { "kind": "authenticode", "signer": "Somebody" },
      "installer": { "kind": "exe", "args": [], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\Y\\Version" } } } }
 ]
})json");
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	for (const char *id : {"unsigned", "undelegated"}) {
		dxr_plan &p = plan(cat, m, id, DXR_PLAN_INSTALL);
		REQUIRE(p.n == 1);
		CHECK(p.steps[0].state == DXR_ST_NOT_FETCHABLE);
		CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
		CHECK(p.todo == 0);
	}
}

TEST_CASE("install: a link-out item is reported with its listing, never fetched")
{
	Cat cat(V2);
	Machine m;
	dxr_plan &p = plan(cat, m, "acme.viewer", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 1);
	CHECK(p.steps[0].state == DXR_ST_NOT_FETCHABLE);
	CHECK(std::string(p.steps[0].reason).find("https://acme.example/viewer") != std::string::npos);
	CHECK(p.gate == DXR_GET_NOT_FETCHABLE);
}

TEST_CASE("detect rules: every kind, and an unknown kind is not a match")
{
	Machine m;
	dxr_env e = m.env();
	char why[256];
	auto match = [&](const char *rules, bool high_only = false) {
		cJSON *r = cJSON_Parse(rules);
		REQUIRE(r != nullptr);
		bool ok = dxr_detect_rules(r, &e, high_only, why, sizeof(why));
		cJSON_Delete(r);
		return ok;
	};
	CHECK_FALSE(match(R"([{"kind":"edid","man":1,"prod":2,"confidence":"high"}])"));
	m.edids = {{1, 2}};
	CHECK(match(R"([{"kind":"edid","man":1,"prod":2,"confidence":"high"}])", true));
	CHECK_FALSE(match(R"([{"kind":"edid","man":1,"prod":2,"confidence":"low"}])", true));

	CHECK_FALSE(match(R"([{"kind":"registry_dword_min","key":"HKLM\\K","value":"N","min":1}])"));
	m.dword["HKLM\\K|N"] = 1;
	CHECK(match(R"([{"kind":"registry_dword_min","key":"HKLM\\K","value":"N","min":1}])"));
	CHECK_FALSE(match(R"([{"kind":"registry_dword_min","key":"HKLM\\K","value":"N","min":2}])"));

	m.sz["HKLM\\K\\Version"] = "3.10";
	CHECK(match(R"([{"kind":"registry_sz_min","key":"HKLM\\K","value":"Version","min":"3.2"}])"));
	CHECK_FALSE(match(R"([{"kind":"registry_sz_min","key":"HKLM\\K","value":"Version","min":"3.11"}])"));

	m.keys.insert("HKLM\\K");
	CHECK(match(R"([{"kind":"registry_key_exists","key":"HKLM\\K"}])"));
	CHECK_FALSE(match(R"([{"kind":"registry_key_exists","key":"HKLM\\Other"}])"));

	// file_exists: an absolute path only, no environment expansion.
	m.files = {"C:\\Program Files\\Acme\\a.dll", "%ProgramFiles%\\Acme\\a.dll", "a.dll"};
	CHECK(match(R"([{"kind":"file_exists","path":"C:\\Program Files\\Acme\\a.dll"}])"));
	CHECK_FALSE(match(R"([{"kind":"file_exists","path":"%ProgramFiles%\\Acme\\a.dll"}])"));
	CHECK_FALSE(match(R"([{"kind":"file_exists","path":"a.dll"}])"));

	m.services.insert("AcmeSvc");
	CHECK(match(R"([{"kind":"service_exists","name":"AcmeSvc"}])"));
	CHECK_FALSE(match(R"([{"kind":"service_exists","name":"Other"}])"));

	CHECK_FALSE(match(R"([{"kind":"telepathy","confidence":"high"}])"));
	CHECK_FALSE(match(R"({"not":"an array"})"));
}

TEST_CASE("detect rules (#2737): edid product range, usb VID:PID, vendor-only rules are never high")
{
	Machine m;
	dxr_env e = m.env();
	char why[256];
	auto match = [&](const char *rules, bool high_only = false) {
		cJSON *r = cJSON_Parse(rules);
		REQUIRE(r != nullptr);
		bool ok = dxr_detect_rules(r, &e, high_only, why, sizeof(why));
		cJSON_Delete(r);
		return ok;
	};
	m.edids = {{44048, 16711}};

	// edid product range: inclusive, high when the catalog says so.
	CHECK(match(R"([{"kind":"edid","man":44048,"prod_min":16700,"prod_max":16711,"confidence":"high"}])", true));
	CHECK(std::string(why).find("high confidence") != std::string::npos);
	CHECK(match(R"([{"kind":"edid","man":44048,"prod_min":16711,"prod_max":16720,"confidence":"high"}])", true));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod_min":16712,"prod_max":16720,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44049,"prod_min":0,"prod_max":65535,"confidence":"high"}])"));
	// Malformed: inverted range, half a range, exact + range, out of 16 bits.
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod_min":16720,"prod_max":16700,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod_min":16700,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod":16711,"prod_max":16720,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod":80000,"confidence":"high"}])"));
	// Not an integer (#2742): 16711.9 is malformed, not truncated to 16711.
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod":16711.9,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048.5,"prod":16711,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod_min":16700.5,"prod_max":16711,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"prod_min":16700,"prod_max":16711.2,"confidence":"high"}])"));
	CHECK(match(R"([{"kind":"edid","man":44048,"prod":16711.0,"confidence":"high"}])", true));

	// Manufacturer only: matches, but never as high confidence (Dell ships 2D monitors).
	CHECK(match(R"([{"kind":"edid","man":44048,"confidence":"high"}])"));
	CHECK(std::string(why).find("low confidence") != std::string::npos);
	CHECK_FALSE(match(R"([{"kind":"edid","man":44048,"confidence":"high"}])", true));

	// usb: exact, range, vendor-only.
	CHECK_FALSE(match(R"([{"kind":"usb","vid":11012,"pid":7,"confidence":"high"}])"));
	m.usb = {{0x046D, 0xC34B}, {11012, 7}};
	CHECK(match(R"([{"kind":"usb","vid":11012,"pid":7,"confidence":"high","note":"tracking camera"}])", true));
	CHECK(std::string(why) == "USB device 2B04:0007 tracking camera (high confidence)");
	CHECK(match(R"([{"kind":"usb","vid":11012,"pid_min":1,"pid_max":9,"confidence":"high"}])", true));
	CHECK_FALSE(match(R"([{"kind":"usb","vid":11012,"pid":8,"confidence":"high"}])"));
	CHECK(match(R"([{"kind":"usb","vid":1133,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"usb","vid":1133,"confidence":"high"}])", true));
	CHECK_FALSE(match(R"([{"kind":"usb","pid":7,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"usb","vid":11012,"pid":7.5,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"usb","vid":11012.1,"pid":7,"confidence":"high"}])"));
	CHECK_FALSE(match(R"([{"kind":"usb","vid":11012,"pid_min":1,"pid_max":9.9,"confidence":"high"}])"));

	// An unknown kind before a matching rule does not stop evaluation.
	const char *unknown_then_edid =
	    R"([{"kind":"telepathy","confidence":"high"},{"kind":"edid","man":44048,"prod":16711,"confidence":"high"}])";
	CHECK(match(unknown_then_edid, true));
}

TEST_CASE("installed version: the catalog's rule, the registration row, then the receipt")
{
	Cat cat(V2);
	Machine m;
	dxr_env e = m.env();
	char v[64], path[512];
	const cJSON *open = dxr_item_find(&cat.c, "open-conversion");
	REQUIRE(dxr_installed_path(open, path, sizeof(path)));
	CHECK(std::string(path) == "HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version");
	CHECK_FALSE(dxr_installed_version(&e, open, v, sizeof(v)));
	m.sz[path] = "0.1.1";
	CHECK(dxr_installed_version(&e, open, v, sizeof(v)));
	CHECK(std::string(v) == "0.1.1");

	// A link-out app has no rule: only a receipt can say it is installed.
	const cJSON *viewer = dxr_item_find(&cat.c, "acme.viewer");
	CHECK_FALSE(dxr_installed_path(viewer, path, sizeof(path)));
	CHECK_FALSE(dxr_installed_version(&e, viewer, v, sizeof(v)));
	m.receipts["acme.viewer"] = receipt("acme.viewer", "3.0.0", "");
	CHECK(dxr_installed_version(&e, viewer, v, sizeof(v)));

	CHECK(dxr_class_is_loaded("display_processor"));
	CHECK(dxr_class_is_loaded("runtime"));
	CHECK_FALSE(dxr_class_is_loaded("app"));
}

TEST_CASE("inventory: list, outdated and receipts")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.69.3";
	m.sz[LEIA_VER] = "2.23.0";
	m.sz["HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version"] = "0.1.1";
	m.receipts["leia-sr"] = receipt("leia-sr", "2.23.0", SHA_LEIA, "runtime");
	m.receipts["open-conversion"] = receipt("open-conversion", "0.1.1", SHA_ACME); // another build
	m.receipts["open-conversion"].uninstall[0] = '\0'; // installed from an entry that names no uninstall command
	dxr_env e = m.env();

	auto state_of = [](const cJSON *arr, const char *id) -> std::string {
		const cJSON *x;
		cJSON_ArrayForEach(x, arr)
		{
			if (strcmp(cJSON_GetObjectItem(x, "id")->valuestring, id) == 0) {
				return cJSON_GetObjectItem(x, "state")->valuestring;
			}
		}
		return "(absent)";
	};

	cJSON *all = dxr_list_catalog(&cat.c, &e, false, false);
	CHECK(cJSON_GetArraySize(all) == 7); // the unknown-class item is not listed
	CHECK(state_of(all, "runtime") == "outdated");
	CHECK(state_of(all, "leia-sr") == "current");
	CHECK(state_of(all, "open-conversion") == "rebuilt");
	CHECK(state_of(all, "browser") == "not_installed");
	CHECK(state_of(all, "acme.viewer") == "not_installed");
	CHECK(state_of(all, "future.thing") == "(absent)");
	const cJSON *x;
	cJSON_ArrayForEach(x, all)
	{
		const std::string id = cJSON_GetObjectItem(x, "id")->valuestring;
		if (id == "acme.viewer") {
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "installable")));
			CHECK(std::string(cJSON_GetObjectItem(x, "listing")->valuestring) ==
			      "https://acme.example/viewer");
		}
		if (id == "acme.depth-pro") {
			CHECK(std::string(cJSON_GetObjectItem(x, "tier")->valuestring) == "verified");
		}
		if (id == "runtime") {
			CHECK(std::string(cJSON_GetObjectItem(x, "tier")->valuestring) == "listed"); // absent = listed
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "receipt")));
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "can_uninstall"))); // no receipt: nothing to run
		}
		// `can_uninstall`: the receipt recorded an uninstall command. A receipt alone is not enough.
		if (id == "leia-sr") {
			CHECK(cJSON_IsTrue(cJSON_GetObjectItem(x, "receipt")));
			CHECK(cJSON_IsTrue(cJSON_GetObjectItem(x, "can_uninstall")));
		}
		if (id == "open-conversion") {
			CHECK(cJSON_IsTrue(cJSON_GetObjectItem(x, "receipt")));
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "can_uninstall")));
		}
		if (id == "browser") {
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(x, "can_uninstall")));
		}
	}
	cJSON_Delete(all);

	cJSON *out = dxr_list_catalog(&cat.c, &e, true, false);
	CHECK(cJSON_GetArraySize(out) == 2);
	CHECK(state_of(out, "runtime") == "outdated");
	CHECK(state_of(out, "open-conversion") == "rebuilt");
	cJSON_Delete(out);

	// A newer runtime than the catalog's is not "outdated".
	m.sz[RT_VER] = "2.71.0";
	out = dxr_list_catalog(&cat.c, &e, true, false);
	CHECK(state_of(out, "runtime") == "(absent)");
	cJSON_Delete(out);

	// `list --installed` is the receipts, with no catalog.
	dxr_receipt rs[3] = {receipt("runtime", "2.70.0", SHA_RT), receipt("leia-sr", "2.23.0", SHA_LEIA, "runtime"),
	                     receipt("acme.depth-pro", "1.4.0", SHA_ACME, "runtime,open-conversion")};
	rs[0].uninstall[0] = '\0'; // the catalog gave no uninstall command for it
	// Where each keeps its version: the runtime's is there, the plug-in's is gone (removed by
	// its own uninstaller, the receipt left behind), the third receipt does not say.
	(void)snprintf(rs[0].version_path, sizeof(rs[0].version_path), "%s", RT_VER);
	(void)snprintf(rs[1].version_path, sizeof(rs[1].version_path), "%s",
	               "HKLM\\Software\\DisplayXR\\Plugins\\Gone\\Version");
	cJSON *inst = dxr_list_receipts(&e, rs, 3);
	REQUIRE(cJSON_GetArraySize(inst) == 3);
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 0), "installed")->valuestring) == "2.71.0");
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 0), "version")->valuestring) == "2.70.0");
	CHECK(cJSON_IsNull(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 1), "installed")));
	CHECK(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 2), "installed") == nullptr);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 0), "can_uninstall")));
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 1), "can_uninstall")));
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(inst, 1), "sha256")->valuestring) == SHA_LEIA);
	cJSON_Delete(inst);

	// Uninstalling something another installed item required is refused.
	char deps[256];
	CHECK(dxr_receipt_dependents(rs, 3, "runtime", deps, sizeof(deps)) == 2);
	CHECK(std::string(deps) == "leia-sr, acme.depth-pro");
	CHECK(dxr_receipt_dependents(rs, 3, "open-conversion", deps, sizeof(deps)) == 1);
	CHECK(dxr_receipt_dependents(rs, 3, "leia-sr", deps, sizeof(deps)) == 0);
	CHECK(dxr_receipt_dependents(rs, 3, "open", deps, sizeof(deps)) == 0); // a prefix is not a match
}

TEST_CASE("list: one call answers a setup page")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.69.3";
	m.edids = {{44048, 16711}};
	m.cached[SHA_ACME] = 8000000;
	dxr_env e = m.env();
	cJSON *all = dxr_list_catalog(&cat.c, &e, false, false);

	// The fields that were there before are still there, unchanged.
	const cJSON *leia = row(all, "leia-sr");
	REQUIRE(leia != nullptr);
	for (const char *k : {"id", "name", "class", "publisher", "tier", "installed", "available", "state",
	                      "installable", "receipt", "can_uninstall"}) {
		INFO(k);
		CHECK(cJSON_GetObjectItem(leia, k) != nullptr);
	}
	CHECK(std::string(cJSON_GetObjectItem(leia, "state")->valuestring) == "not_installed");

	// Hardware match, the schema-1 name, and what installing it would fetch.
	CHECK(std::string(cJSON_GetObjectItem(leia, "detected")->valuestring) == "high");
	CHECK(std::string(cJSON_GetObjectItem(leia, "evidence")->valuestring).find("DELL_8K32") != std::string::npos);
	CHECK(std::string(cJSON_GetArrayItem(cJSON_GetObjectItem(leia, "aliases"), 0)->valuestring) == "leia_plugin");
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(leia, "recommended")));
	CHECK(cJSON_GetObjectItem(leia, "size")->valuedouble == 30000000);
	CHECK(cJSON_GetObjectItem(leia, "download")->valuedouble == 30000000);
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(leia, "compatible")));
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(leia, "prerequisites")) == 0);

	// The recommended flag and the summary come from the catalog.
	const cJSON *open = row(all, "open-conversion");
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(open, "recommended")));
	CHECK(std::string(cJSON_GetObjectItem(open, "summary")->valuestring) ==
	      "2D to 3D conversion with open models.");
	CHECK(std::string(cJSON_GetObjectItem(open, "detected")->valuestring) == "none");
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(open, "aliases")) == 0);

	// download = the item's asset plus its unmet external prerequisite's asset,
	// minus what the cache holds. The runtime and other items have their own rows.
	const cJSON *acme = row(all, "acme.depth-pro");
	CHECK(cJSON_GetObjectItem(acme, "size")->valuedouble == 18000000);
	CHECK(cJSON_GetObjectItem(acme, "download")->valuedouble == (18000000 - 8000000) + 20000000);
	const cJSON *pre = cJSON_GetObjectItem(acme, "prerequisites");
	REQUIRE(cJSON_GetArraySize(pre) == 1);
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "name")->valuestring) ==
	      "Acme Depth Runtime");
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "met")));
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "installable")));

	// A detection-only prerequisite is reported with its state, and adds nothing to the download.
	const cJSON *hands = row(all, "handco.hands");
	CHECK(cJSON_GetObjectItem(hands, "download")->valuedouble == 2000000);
	pre = cJSON_GetObjectItem(hands, "prerequisites");
	REQUIRE(cJSON_GetArraySize(pre) == 1);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "met")));
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "installable")));
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(hands, "compatible"))); // 2.69.3 is inside its range

	// The runtime row: outdated, its own download, never judged against itself.
	const cJSON *rt = row(all, "runtime");
	CHECK(cJSON_GetObjectItem(rt, "download")->valuedouble == 50000000);
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(rt, "compatible")));

	// A link-out fetches nothing.
	CHECK(cJSON_GetObjectItem(row(all, "acme.viewer"), "download")->valuedouble == 0);
	cJSON_Delete(all);

	// A prerequisite that is present is `met`; an installed item fetches nothing.
	m.keys.insert("HKLM\\SOFTWARE\\Handco\\TrackingService");
	m.sz[LEIA_VER] = "2.23.0";
	all = dxr_list_catalog(&cat.c, &e, false, false);
	pre = cJSON_GetObjectItem(row(all, "handco.hands"), "prerequisites");
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "met")));
	CHECK(cJSON_GetObjectItem(row(all, "leia-sr"), "download")->valuedouble == 0);
	cJSON_Delete(all);
}

// The shape of the published `leia-conversion` item: a first-party item whose external
// prerequisite (a 279 MB runtime) carries its own signed installer. The Dashboard showed
// "Download 638 KB" for it (the item's own asset alone) on a machine without the prerequisite.
#define SHA_LC "8888888888888888888888888888888888888888888888888888888888888888"
#define SHA_LC_RT "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
const double LC_SIZE = 653328, LC_RT_SIZE = 279389632;
const char *LC = R"json({
 "schema": 2, "serial": 100, "generated": "2026-11-10T00:00:00Z", "expires": "2026-12-10T00:00:00Z",
 "channel": "stable",
 "publishers": {
  "displayxr": { "name": "DisplayXR", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ] } }
 },
 "items": [
  { "id": "runtime", "class": "runtime", "name": "DisplayXR Runtime", "publisher": "displayxr", "version": "2.71.1",
    "assets": { "windows-x64": { "version": "2.71.1", "file": "DisplayXRSetup-2.71.1.exe", "size": 50000000,
      "sha256": ")json" SHA_RT R"json(", "urls": ["https://example.invalid/rt.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S", "/NOSTART"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Runtime\\Version" } } } },
  { "id": "leia-conversion", "aliases": ["leia_conversion"], "class": "conversion_provider",
    "registered_id": "leia-conversion", "name": "DXR Leia Conversion", "publisher": "displayxr", "version": "0.2.0",
    "requires": [
     { "kind": "runtime", "version": ">=2.41.0" },
     { "kind": "external", "name": "Leia conversion runtime", "min_version": "0.4.6",
       "detect": [ { "kind": "registry_sz_min", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "Version", "min": "0.4.6" } ],
       "terms_url": "https://example.invalid/neurd-EULA.txt",
       "terms_sha256": ")json" SHA_TERMS_FIXTURE R"json(", "terms_size": 1234,
       "asset": { "windows-x64": { "version": "0.5.1", "file": "NeurD-Runtime-0.5.1+214.4278742-leia-win64.exe",
         "size": 279389632, "sha256": ")json" SHA_LC_RT R"json(", "urls": ["https://example.invalid/neurd.exe"],
         "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
         "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
         "installed": { "kind": "registry_sz", "path": "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version" } } } } ],
    "assets": { "windows-x64": { "version": "0.2.0", "file": "DisplayXRLeiaConversionSetup-0.2.0.exe", "size": 653328,
      "sha256": ")json" SHA_LC R"json(", "urls": ["https://example.invalid/lc.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version" } } } }
 ]
})json";

TEST_CASE("list: an external prerequisite's installer counts in download and install_size, cache-aware")
{
	Cat cat(LC);
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	// The registry_sz_min detector reads the value through reg_sz as "<key>\<value>".
	const std::string neurd = "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version";

	// As `install leia-conversion` plans it: the prerequisite's installer, then the item's.
	auto check = [&](double want_download, double want_install_size) {
		// With and without --no-runtime (the Dashboard passes it).
		for (bool fixed : {false, true}) {
			INFO("fixed_runtime=" << fixed);
			dxr_env e = m.env();
			cJSON *all = dxr_list_catalog(&cat.c, &e, false, fixed);
			const cJSON *lc = row(all, "leia-conversion");
			REQUIRE(lc != nullptr);
			CHECK(cJSON_GetObjectItem(lc, "size")->valuedouble == LC_SIZE);
			CHECK(cJSON_GetObjectItem(lc, "download")->valuedouble == want_download);
			REQUIRE(cJSON_GetObjectItem(lc, "install_size") != nullptr);
			CHECK(cJSON_GetObjectItem(lc, "install_size")->valuedouble == want_install_size);
			cJSON_Delete(all);
		}
		// `plan` agrees: the same bytes, the runtime (current here) contributing nothing.
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		CHECK(p.total_download == want_download);
		CHECK(p.total_size == want_install_size);
	};

	SECTION("nothing cached: both installers are fetched")
	{
		check(LC_RT_SIZE + LC_SIZE, LC_RT_SIZE + LC_SIZE);
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *pre = cJSON_GetObjectItem(row(all, "leia-conversion"), "prerequisites");
		REQUIRE(cJSON_GetArraySize(pre) == 1);
		CHECK_FALSE(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "met")));
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(pre, 0), "installable")));
		cJSON_Delete(all);
	}
	SECTION("part of the prerequisite is in the download cache")
	{
		m.cached[SHA_LC_RT] = 100000000;
		check(LC_RT_SIZE - 100000000 + LC_SIZE, LC_RT_SIZE + LC_SIZE);
	}
	SECTION("the prerequisite is cached whole, the item is not")
	{
		m.cached[SHA_LC_RT] = (uint64_t)LC_RT_SIZE;
		check(LC_SIZE, LC_RT_SIZE + LC_SIZE);
	}
	SECTION("both cached: nothing to fetch, but both installers still run")
	{
		// The case the Dashboard showed as "Download 638 KB": `download` 0 made it fall back
		// to `size`, the item's own asset, which leaves the prerequisite out.
		m.cached[SHA_LC_RT] = (uint64_t)LC_RT_SIZE;
		m.cached[SHA_LC] = (uint64_t)LC_SIZE;
		check(0, LC_RT_SIZE + LC_SIZE);
	}
	SECTION("the prerequisite is present: the item's installer alone")
	{
		m.sz[neurd] = "0.5.1";
		check(LC_SIZE, LC_SIZE);
	}
	SECTION("everything installed: nothing at all")
	{
		m.sz[neurd] = "0.5.1";
		m.sz["HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version"] = "0.2.0";
		check(0, 0);
	}
}

// The published leia-conversion item with the `replace` rule the generator emits on its
// prerequisite: an internal or research edition of the prerequisite that is already on the
// machine is replaced by the catalog's public build when the item is installed or updated.
// Never a downgrade, never a vendor-licensed edition, never on a machine that opted out.
std::string
lc_with_replace()
{
	cJSON *doc = cJSON_Parse(LC);
	REQUIRE(doc != nullptr);
	cJSON *items = cJSON_GetObjectItem(doc, "items");
	cJSON *ext = cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetArrayItem(items, 1), "requires"), 1);
	REQUIRE(std::string(cJSON_GetObjectItem(ext, "kind")->valuestring) == "external");
	cJSON *replace = cJSON_Parse(R"json({ "when": [
	  [ { "kind": "registry_sz_equals", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "Edition", "equals": "internal" } ],
	  [ { "kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "Edition" },
	    { "kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "", "file": "LexActivator.dll" },
	    { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "Version", "substring": "-leia" } ]
	] })json");
	REQUIRE(replace != nullptr);
	cJSON_AddItemToObject(ext, "replace", replace);
	char *s = cJSON_PrintUnformatted(doc);
	std::string out = s;
	cJSON_free(s);
	cJSON_Delete(doc);
	return out;
}

TEST_CASE("external prerequisite: an edition the catalog replaces is updated with the item, and only then")
{
	const std::string body = lc_with_replace();
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	const std::string key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";
	const std::string dir = "C:\\Program Files\\LeiaInc\\NeurD";
	const std::string lex = dir + "\\LexActivator.dll";
	const char *item_ver = "HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version";
	// A copy of the prerequisite on the machine, as its installer registers it.
	auto present = [&](const char *version, const char *edition) {
		m.keys.insert(key);
		m.sz[key + "\\Version"] = version;
		m.sz[key + "\\"] = dir; // the key's default value: the install directory
		if (edition != nullptr) {
			m.sz[key + "\\Edition"] = edition;
		}
	};

	struct Want
	{
		const char *action;
		bool replaceable;
		bool step; // an external step that needs work
	};
	auto check = [&](Want w) -> dxr_plan & {
		dxr_env e = m.env();
		for (bool fixed : {false, true}) {
			INFO("fixed_runtime=" << fixed);
			cJSON *all = dxr_list_catalog(&cat.c, &e, false, fixed);
			const cJSON *lc = row(all, "leia-conversion");
			REQUIRE(lc != nullptr);
			const cJSON *pre = cJSON_GetObjectItem(lc, "prerequisites");
			REQUIRE(cJSON_GetArraySize(pre) == 1);
			const cJSON *q = cJSON_GetArrayItem(pre, 0);
			CHECK(std::string(cJSON_GetObjectItem(q, "action")->valuestring) == w.action);
			CHECK(cJSON_IsTrue(cJSON_GetObjectItem(q, "replaceable")) == w.replaceable);
			// The prerequisite's installer is in the item's sizes exactly when it runs.
			const bool item_todo = m.sz.count(item_ver) == 0;
			const double own = item_todo ? LC_SIZE : 0;
			CHECK(cJSON_GetObjectItem(lc, "download")->valuedouble == own + (w.step ? LC_RT_SIZE : 0));
			CHECK(cJSON_GetObjectItem(lc, "install_size")->valuedouble == own + (w.step ? LC_RT_SIZE : 0));
			cJSON_Delete(all);
		}
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		INFO(text(p));
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		CHECK((x != nullptr && dxr_step_needs_work(x)) == w.step);
		REQUIRE(p.n_prereqs == 1);
		CHECK(p.prereqs[0].replaceable == w.replaceable);
		CHECK(json(p).find(std::string("\"action\":\"") + w.action + "\"") != std::string::npos);
		return p;
	};

	SECTION("absent: installed before the item")
	{
		dxr_plan &p = check({"install", false, true});
		CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL)->state == DXR_ST_MISSING);
		CHECK_FALSE(step(p, "leia-conversion", DXR_STEP_EXTERNAL)->replace);
	}
	SECTION("Edition internal: updated before the item, and counted")
	{
		present("0.5.0+207.36565b7", "internal");
		dxr_plan &p = check({"update", true, true});
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		CHECK(x->state == DXR_ST_TOO_OLD);
		CHECK(x->replace);
		CHECK(std::string(x->installed) == "0.5.0+207.36565b7");
		CHECK(std::string(x->target) == "0.5.1");
		CHECK(index_of(p, "Leia conversion runtime") >= 0);
		CHECK(index_of(p, "Leia conversion runtime") <
		      index_of(p, "leia_conversion")); // the item, by its schema-1 name
		CHECK(p.total_size == LC_RT_SIZE + LC_SIZE);
		CHECK(p.total_download == LC_RT_SIZE + LC_SIZE);
		CHECK(p.todo == 2);
		CHECK(text(p).find("is an edition the catalog replaces -> update to 0.5.1") != std::string::npos);
		CHECK(json(p).find("\"state\":\"too_old\"") != std::string::npos);
	}
	SECTION("Edition internal at the catalog's own number: updated (two editions share it)")
	{
		present("0.5.1-v0.5.1-leia1-DEV+214.4278742", "Internal");
		check({"update", true, true});
	}
	SECTION("no Edition, no licensing library, internal Version: an older internal build, updated")
	{
		present("0.5.0+207.36565b7", nullptr);
		check({"update", true, true});
	}
	SECTION("no Edition, no licensing library, internal QA build at the catalog's number: updated")
	{
		present("0.5.1-v0.5.1-rc3-QA+18.abcdef0", nullptr);
		dxr_plan &p = check({"update", true, true});
		CHECK(std::string(step(p, "leia-conversion", DXR_STEP_EXTERNAL)->installed) ==
		      "0.5.1-v0.5.1-rc3-QA+18.abcdef0");
	}
	SECTION("no Edition, no licensing library, public leia1 build: untouched (no reinstall loop)")
	{
		// The public build from before `Edition` existed. Equal numeric version, and the
		// legacy group's first two conditions hold; only `-leia` in Version keeps it from
		// being reinstalled on every install/update of leia-conversion.
		present("0.5.1-v0.5.1-leia1-DEV+214.4278742", nullptr);
		dxr_plan &p = check({"none", false, false});
		CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL) == nullptr);
		CHECK(p.total_size == LC_SIZE);
		CHECK(p.total_download == LC_SIZE);
	}
	SECTION("no Edition, licensing library present: a licensed edition, untouched")
	{
		present("0.5.0", nullptr);
		m.files.insert(lex);
		check({"none", false, false});
	}
	SECTION("no Edition and the install directory cannot be read: untouched")
	{
		present("0.5.0", nullptr);
		m.sz.erase(key + "\\");
		check({"none", false, false});
	}
	SECTION("Edition leia (the public build): untouched")
	{
		present("0.5.0", "leia");
		check({"none", false, false});
	}
	SECTION("Edition of a vendor's own licence: untouched")
	{
		present("0.5.0", "L20270908");
		check({"none", false, false});
	}
	SECTION("a copy newer than the catalog's: untouched, whatever its edition")
	{
		present("0.6.0", "internal");
		check({"none", false, false});
	}
	SECTION("the machine opted out: kept, and the plan says so")
	{
		present("0.5.0", "internal");
		m.dword["HKLM\\SOFTWARE\\DisplayXR\\Catalog|KeepExistingPrerequisites"] = 1;
		dxr_plan &p = check({"keep", true, false});
		CHECK(text(p).find("kept as it is by this machine's setting") != std::string::npos);
		// A zero is not an opt-out.
		m.dword["HKLM\\SOFTWARE\\DisplayXR\\Catalog|KeepExistingPrerequisites"] = 0;
		check({"update", true, true});
	}
	SECTION("the item is current: reported replaceable, and nothing is planned")
	{
		present("0.5.0", "internal");
		m.sz[item_ver] = "0.2.0";
		dxr_plan &p = check({"none", true, false});
		CHECK(p.todo == 0);
		// `ensure-for` (the caller installs the item itself) does replace it.
		p = plan(cat, m, "leia-conversion", DXR_PLAN_ENSURE, nullptr, true);
		CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL) != nullptr);
	}
	SECTION("an outdated item: its update carries the prerequisite's")
	{
		present("0.5.0", "internal");
		m.sz[item_ver] = "0.1.0";
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		REQUIRE(step(p, "leia-conversion", DXR_STEP_EXTERNAL) != nullptr);
		CHECK(step(p, "leia-conversion")->state == DXR_ST_TOO_OLD);
		CHECK(p.total_size == LC_RT_SIZE + LC_SIZE);
	}
}

TEST_CASE("external prerequisite: replace.notice is shown only when a present copy is replaced")
{
	std::string body = lc_with_replace();
	const std::string from = "\"replace\":{\"when\":[";
	const size_t at = body.find(from);
	REQUIRE(at != std::string::npos);
	body.replace(at, from.size(), "\"replace\":{\"notice\":\"NOTICE-1\",\"when\":[");
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	const std::string key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";
	SECTION("absent: installed, no notice")
	{
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		CHECK(json(p).find("NOTICE-1") == std::string::npos);
		CHECK(text(p).find("NOTICE-1") == std::string::npos);
	}
	SECTION("a replaceable copy: the notice is in the plan, its text and the list row")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.0";
		m.sz[key + "\\Edition"] = "internal";
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		CHECK(json(p).find("\"notice\":\"NOTICE-1\"") != std::string::npos);
		CHECK(text(p).find("Before ") != std::string::npos);
		CHECK(text(p).find("NOTICE-1") != std::string::npos);
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *q =
		    cJSON_GetArrayItem(cJSON_GetObjectItem(row(all, "leia-conversion"), "prerequisites"), 0);
		REQUIRE(cJSON_IsString(cJSON_GetObjectItem(q, "notice")));
		CHECK(std::string(cJSON_GetObjectItem(q, "notice")->valuestring) == "NOTICE-1");
		cJSON_Delete(all);
	}
	SECTION("a copy that is kept (a licensed edition): no notice")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.0";
		m.sz[key + "\\Edition"] = "leia";
		dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
		CHECK(json(p).find("NOTICE-1") == std::string::npos);
	}
}

// FIXTURE licence hashes: never the hash of a real licence text. The mechanism is what is
// tested (a changed hash asks again, a mismatch is refused, a recorded hash is not asked for).
#define SHA_TERMS_V1 "1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e"
#define SHA_TERMS_V2 "2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e2e"
const char *TERMS_URL = "https://example.com/r/EULA.txt";
const char *TERMS_NAME = "Leia conversion runtime";
const char *TERMS_RECORD = "HKLM\\SOFTWARE\\DisplayXR\\Catalog\\AcceptedTerms\\Leia conversion runtime\\Sha256";

// lc_with_replace() whose prerequisite names its licence: `terms_url`, and the hash of the
// text unless @p sha is null. @p item_extra is merged into the leia-conversion item
// (`recommended`, `detect`) for the default and ensure-for passes.
std::string
lc_with_terms(const char *url, const char *sha = SHA_TERMS_V1, const char *item_extra = nullptr)
{
	const std::string base = lc_with_replace();
	cJSON *doc = cJSON_Parse(base.c_str());
	REQUIRE(doc != nullptr);
	cJSON *item = cJSON_GetArrayItem(cJSON_GetObjectItem(doc, "items"), 1);
	cJSON *ext = cJSON_GetArrayItem(cJSON_GetObjectItem(item, "requires"), 1);
	// Replaces the fixture licence LC carries.
	cJSON_DeleteItemFromObject(ext, "terms_url");
	cJSON_DeleteItemFromObject(ext, "terms_sha256");
	cJSON_DeleteItemFromObject(ext, "terms_size");
	cJSON_AddStringToObject(ext, "terms_url", url);
	if (sha != nullptr) {
		cJSON_AddStringToObject(ext, "terms_sha256", sha);
		cJSON_AddNumberToObject(ext, "terms_size", 1234);
	}
	if (item_extra != nullptr) {
		cJSON *extra = cJSON_Parse(item_extra);
		REQUIRE(extra != nullptr);
		cJSON *x = extra->child;
		while (x != nullptr) {
			cJSON *next = x->next;
			cJSON_AddItemToObject(item, x->string, cJSON_DetachItemViaPointer(extra, x));
			x = next;
		}
		cJSON_Delete(extra);
	}
	char *s = cJSON_PrintUnformatted(doc);
	std::string out = s;
	cJSON_free(s);
	cJSON_Delete(doc);
	return out;
}

const dxr_plan &
plan_accepting(Cat &cat, Machine &m, const char *x, dxr_plan_mode mode, std::vector<std::string> accept)
{
	static dxr_acceptance acc[DXR_MAX_ACCEPT];
	int n = 0;
	for (const auto &a : accept) {
		REQUIRE(dxr_acceptance_parse(a.c_str(), &acc[n]));
		n++;
	}
	dxr_plan &p = fresh_plan();
	dxr_env e = m.env();
	dxr_plan_opts opts = {true, acc, n};
	dxr_make_plan(&cat.c, &e, x, nullptr, mode, &opts, &p);
	return p;
}

const cJSON *
prereq_row(const cJSON *plan_or_row, int i = 0)
{
	return cJSON_GetArrayItem(cJSON_GetObjectItem(plan_or_row, "prerequisites"), i);
}

TEST_CASE("licence acceptance: --accept-license <name>=<sha256> parses strictly", "[get][terms]")
{
	dxr_acceptance a;
	CHECK(dxr_acceptance_parse("Leia conversion runtime=" SHA_TERMS_V1, &a));
	CHECK(std::string(a.name) == "Leia conversion runtime");
	CHECK(std::string(a.sha256) == SHA_TERMS_V1);
	// Any case in, lowercase kept; the split is at the LAST '='.
	CHECK(dxr_acceptance_parse("a=b=1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E", &a));
	CHECK(std::string(a.name) == "a=b");
	CHECK(std::string(a.sha256) == SHA_TERMS_V1);
	CHECK_FALSE(dxr_acceptance_parse("no-hash", &a));
	CHECK_FALSE(dxr_acceptance_parse("=" SHA_TERMS_V1, &a));
	CHECK_FALSE(dxr_acceptance_parse("x=1e1e", &a));
	CHECK_FALSE(dxr_acceptance_parse("x=" SHA_TERMS_V1 "00", &a));
	CHECK_FALSE(dxr_acceptance_parse("x=zz1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e1e", &a));
	CHECK_FALSE(dxr_acceptance_parse("a\\b=" SHA_TERMS_V1, &a)); // not a registry key name
}

TEST_CASE("licence acceptance: a prerequisite that names a licence installs only once that text is accepted",
          "[get][terms]")
{
	const std::string body = lc_with_terms(TERMS_URL);
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	const std::string key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";
	const std::string accept_v1 = std::string(TERMS_NAME) + "=" + SHA_TERMS_V1;

	SECTION("absent, nothing accepted: the plan stops before elevation (44), and says how to accept")
	{
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {});
		CHECK(p.needs_acceptance == 1);
		REQUIRE(p.n_prereqs == 1);
		CHECK(p.prereqs[0].needs_acceptance);
		CHECK_FALSE(p.prereqs[0].terms_accepted);
		CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ACCEPTANCE);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NEEDS_ACCEPTANCE); // elevated or not: never runs
		CHECK(std::string(dxr_install_result_word(DXR_INSTALL_NEEDS_ACCEPTANCE, 44)) == "needs_acceptance");
		const std::string t = text(p);
		CHECK(t.find("requires accepting Leia conversion runtime's licence: " + std::string(TERMS_URL)) !=
		      std::string::npos);
		// The hash to accept is never in the plan: only `dxr-get terms` gives it, after the text.
		CHECK(t.find("dxr-get terms \"" + std::string(TERMS_NAME) + "\"") != std::string::npos);
		CHECK(t.find(SHA_TERMS_V1) == std::string::npos);
		CHECK(t.find("installing it accepts") == std::string::npos); // the old wording is gone
		cJSON *doc = cJSON_Parse(json(p).c_str());
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(doc, "needs_acceptance")));
		const cJSON *q = prereq_row(doc);
		CHECK(std::string(cJSON_GetObjectItem(q, "action")->valuestring) == "install");
		CHECK(std::string(cJSON_GetObjectItem(q, "terms_url")->valuestring) == TERMS_URL);
		CHECK(std::string(cJSON_GetObjectItem(q, "terms_sha256")->valuestring) == SHA_TERMS_V1);
		CHECK(cJSON_GetObjectItem(q, "terms_size")->valuedouble == 1234);
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(q, "terms_accepted")));
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(q, "needs_acceptance")));
		cJSON_Delete(doc);
		// The setup page reads the same fields from `list --json`.
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *lq = prereq_row(row(all, "leia-conversion"));
		CHECK(std::string(cJSON_GetObjectItem(lq, "terms_sha256")->valuestring) == SHA_TERMS_V1);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(lq, "needs_acceptance")));
		cJSON_Delete(all);
		// ensure-for stops the same way.
		const dxr_plan &pe = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_ENSURE, {});
		CHECK(pe.needs_acceptance == 1);
	}
	SECTION("accepted on this run, for exactly that text: it runs, and the evidence is to be written")
	{
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1});
		CHECK(p.needs_acceptance == 0);
		CHECK(p.prereqs[0].terms_accepted);
		CHECK(p.prereqs[0].accepted_now);
		CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ADMIN);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_PROCEED);
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(x != nullptr);
		CHECK(x->prereq == 0);
		CHECK(text(p).find("its licence is accepted") != std::string::npos);
		// The name is matched without regard to case, the hash likewise.
		const dxr_plan &p2 =
		    plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL,
		                   {"LEIA CONVERSION RUNTIME=1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E"
		                    "1E1E1E1E1E1E"});
		CHECK(p2.needs_acceptance == 0);
	}
	SECTION("accepted for another text (a hash that is not the catalog's): refused")
	{
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL,
		                                   {std::string(TERMS_NAME) + "=" + SHA_TERMS_V2});
		CHECK(p.needs_acceptance == 1);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NEEDS_ACCEPTANCE);
		// Another prerequisite's acceptance does not count either.
		const dxr_plan &p2 = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL,
		                                    {std::string("LeiaSR Runtime=") + SHA_TERMS_V1});
		CHECK(p2.needs_acceptance == 1);
	}
	SECTION("recorded on this machine for the same text: no new acceptance, nothing new is recorded")
	{
		m.sz[TERMS_RECORD] = SHA_TERMS_V1;
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {});
		CHECK(p.needs_acceptance == 0);
		CHECK(p.prereqs[0].terms_accepted);
		CHECK_FALSE(p.prereqs[0].accepted_now);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_PROCEED);
	}
	SECTION("recorded for an earlier text: revised terms are asked for again")
	{
		m.sz[TERMS_RECORD] = SHA_TERMS_V2;
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {});
		CHECK(p.needs_acceptance == 1);
		CHECK_FALSE(p.prereqs[0].terms_accepted);
		const dxr_plan &p2 = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1});
		CHECK(p2.needs_acceptance == 0);
		CHECK(p2.prereqs[0].accepted_now);
	}
	SECTION("the replace side effect (ADR-064 §6 Amendment 1) needs the acceptance too")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.0";
		m.sz[key + "\\Edition"] = "internal";
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {});
		CHECK(p.prereqs[0].action == DXR_PRE_UPDATE);
		CHECK(p.needs_acceptance == 1);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NEEDS_ACCEPTANCE);
		CHECK(plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1}).needs_acceptance == 0);
	}
	SECTION("a copy that is kept: its installer does not run, nothing to accept")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.0";
		m.sz[key + "\\Edition"] = "leia";
		const dxr_plan &p = plan_accepting(cat, m, "leia-conversion", DXR_PLAN_INSTALL, {});
		CHECK(p.needs_acceptance == 0);
		CHECK_FALSE(p.prereqs[0].needs_acceptance);
		CHECK(text(p).find("requires accepting") == std::string::npos);
	}
	SECTION("the catalog names the licence but not the hash of its text: never installed")
	{
		const std::string nohash = lc_with_terms(TERMS_URL, nullptr);
		Cat c2(nohash.c_str());
		REQUIRE(c2.rc == DXR_GET_OK);
		const dxr_plan &p = plan_accepting(c2, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1});
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(x != nullptr);
		CHECK(x->state == DXR_ST_NOT_FETCHABLE);
		CHECK(std::string(x->reason).find("not the hash of its text") != std::string::npos);
	}
	SECTION("an installable prerequisite that names NO licence fails CLOSED: never installed")
	{
		cJSON *doc = cJSON_Parse(lc_with_replace().c_str());
		REQUIRE(doc != nullptr);
		cJSON *ext = cJSON_GetArrayItem(
		    cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(doc, "items"), 1), "requires"), 1);
		cJSON_DeleteItemFromObject(ext, "terms_url");
		cJSON_DeleteItemFromObject(ext, "terms_sha256");
		cJSON_DeleteItemFromObject(ext, "terms_size");
		char *body = cJSON_PrintUnformatted(doc);
		Cat c2(body);
		cJSON_free(body);
		cJSON_Delete(doc);
		REQUIRE(c2.rc == DXR_GET_OK);
		const dxr_plan &p = plan_accepting(c2, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1});
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(x != nullptr);
		CHECK(x->state == DXR_ST_NOT_FETCHABLE);
		CHECK_FALSE(dxr_step_needs_work(x));
		CHECK(std::string(x->reason).find("names no licence") != std::string::npos);
		REQUIRE(p.n_prereqs == 1);
		CHECK_FALSE(p.prereqs[0].installable);
		CHECK(p.needs_acceptance == 0);
	}
	SECTION("a terms_url that is not https fails CLOSED: the prerequisite is not installable, accepted or not")
	{
		for (const char *url : {"http://example.com/r/EULA.txt", "file:///C:/EULA.txt", "", "ftp://x/EULA"}) {
			INFO(url);
			std::string bad = lc_with_terms(url);
			Cat c2(bad.c_str());
			REQUIRE(c2.rc == DXR_GET_OK);
			for (const std::vector<std::string> &acc :
			     {std::vector<std::string>{}, std::vector<std::string>{accept_v1}}) {
				const dxr_plan &p = plan_accepting(c2, m, "leia-conversion", DXR_PLAN_INSTALL, acc);
				const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
				REQUIRE(x != nullptr);
				CHECK(x->state == DXR_ST_NOT_FETCHABLE);
				CHECK_FALSE(dxr_step_needs_work(x));
				CHECK(std::string(x->reason).find("not https") != std::string::npos);
				// Like a prerequisite of no definite licence text, or an unsigned one: its
				// installer never runs, whatever was accepted.
				for (int i = 0; i < p.n; i++) {
					CHECK_FALSE(
					    (p.steps[i].kind == DXR_STEP_EXTERNAL && dxr_step_needs_work(&p.steps[i])));
				}
				CHECK(p.needs_acceptance == 0); // nothing to accept: it is not offered at all
				REQUIRE(p.n_prereqs == 1);
				CHECK_FALSE(p.prereqs[0].installable);
				CHECK_FALSE(p.prereqs[0].terms_accepted);
				CHECK(json(p).find("terms_url") == std::string::npos); // never shown as a link
			}
		}
		// Not a string at all: the same.
		std::string odd = lc_with_terms(TERMS_URL);
		const std::string from = std::string("\"terms_url\":\"") + TERMS_URL + "\"";
		odd.replace(odd.find(from), from.size(), "\"terms_url\":42");
		Cat c3(odd.c_str());
		REQUIRE(c3.rc == DXR_GET_OK);
		const dxr_step *y = step(plan_accepting(c3, m, "leia-conversion", DXR_PLAN_INSTALL, {accept_v1}),
		                         "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(y != nullptr);
		CHECK(y->state == DXR_ST_NOT_FETCHABLE);
	}
	SECTION("dxr-get terms <name>: found by name, any case")
	{
		const cJSON *r = dxr_find_terms(&cat.c, "leia CONVERSION runtime");
		REQUIRE(r != nullptr);
		CHECK(std::string(cJSON_GetObjectItem(r, "terms_sha256")->valuestring) == SHA_TERMS_V1);
		CHECK(dxr_find_terms(&cat.c, "Nothing of that name") == nullptr);
	}
}

// `dxr-get terms <name> --json`: "accepted" never stands next to a text that was not verified.
TEST_CASE("licence acceptance: terms --json reads accepted only for a verified text", "[get][terms]")
{
	auto report = [](int fetched, int code, bool recorded, const char *actual) {
		dxr_terms_report r = {};
		r.name = TERMS_NAME;
		r.url = TERMS_URL;
		r.sha256 = SHA_TERMS_V1;
		r.size = 1234;
		r.actual_sha256 = actual;
		r.fetched = fetched;
		r.code = code;
		r.recorded = recorded;
		r.encoding = fetched == DXR_GET_OK ? "utf-8" : nullptr;
		cJSON *o = dxr_terms_report_json(&r);
		REQUIRE(o != nullptr);
		return o;
	};
	SECTION("published text does not match the catalog's hash, record for that hash exists")
	{
		cJSON *o = report(DXR_GET_VERIFY, DXR_GET_VERIFY, true,
		                  "0000000000000000000000000000000000000000000000000000000000000000");
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "verified")));
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "accepted")));
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(o, "recorded")));
		cJSON_Delete(o);
	}
	SECTION("text could not be fetched")
	{
		cJSON *o = report(DXR_GET_DOWNLOAD, DXR_GET_DOWNLOAD, true, "");
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "accepted")));
		CHECK(cJSON_IsNull(cJSON_GetObjectItem(o, "actual_sha256")));
		cJSON_Delete(o);
	}
	SECTION("verified but not displayable")
	{
		cJSON *o = report(DXR_GET_OK, DXR_GET_VERIFY, true, SHA_TERMS_V1);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(o, "verified")));
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "accepted")));
		cJSON_Delete(o);
	}
	SECTION("verified, shown, and recorded: accepted")
	{
		cJSON *o = report(DXR_GET_OK, DXR_GET_OK, true, SHA_TERMS_V1);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(o, "accepted")));
		cJSON_Delete(o);
	}
	SECTION("verified, no record: not accepted")
	{
		cJSON *o = report(DXR_GET_OK, DXR_GET_OK, false, SHA_TERMS_V1);
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "accepted")));
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(o, "recorded")));
		cJSON_Delete(o);
	}
}

// `install <id>` with prereqs_of_current (what dxr-get's install verb sets): accepting a declined
// licence later must install the prerequisite even though the item itself is current.
const dxr_plan &
plan_named(Cat &cat, Machine &m, const char *x, std::vector<std::string> accept, bool prereqs_of_current = true)
{
	static dxr_acceptance acc[DXR_MAX_ACCEPT];
	int n = 0;
	for (const auto &a : accept) {
		REQUIRE(dxr_acceptance_parse(a.c_str(), &acc[n]));
		n++;
	}
	dxr_plan &p = fresh_plan();
	dxr_env e = m.env();
	dxr_plan_opts opts = {true, acc, n, prereqs_of_current};
	dxr_make_plan(&cat.c, &e, x, nullptr, DXR_PLAN_INSTALL, &opts, &p);
	return p;
}

TEST_CASE("install <id> --again: the named item's own installer once more, and nothing else", "[get]")
{
	Cat cat(lc_with_terms(TERMS_URL).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	const std::string ver = "HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version";
	m.sz[ver] = "0.2.0"; // current
	const std::string accept_v1 = std::string(TERMS_NAME) + "=" + SHA_TERMS_V1;
	static dxr_acceptance acc;
	REQUIRE(dxr_acceptance_parse(accept_v1.c_str(), &acc));
	dxr_plan_opts opts = {};
	opts.no_runtime = true;
	opts.accepted = &acc;
	opts.n_accepted = 1;
	auto plan = [&](bool again, enum dxr_plan_mode mode = DXR_PLAN_INSTALL) -> const dxr_plan & {
		opts.again = again;
		dxr_plan &p = fresh_plan();
		dxr_env e = m.env();
		dxr_make_plan(&cat.c, &e, "leia-conversion", nullptr, mode, &opts, &p);
		return p;
	};
	CHECK(dxr_install_judge(&plan(false), true) == DXR_INSTALL_NOTHING);

	const dxr_plan &p = plan(true);
	const dxr_step *own = step(p, "leia-conversion", DXR_STEP_ITEM);
	REQUIRE(own != nullptr);
	CHECK(own->rebuild);
	CHECK(dxr_step_needs_work(own));
	CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ADMIN);
	CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_PROCEED);
	for (int i = 0; i < p.n; i++) {
		if (p.steps[i].kind == DXR_STEP_ITEM && &p.steps[i] != own) {
			CHECK_FALSE(dxr_step_needs_work(&p.steps[i])); // not the runtime, not what it requires
		}
	}
	// Only `install <id>`: an installer's own `ensure-for` never reinstalls.
	const dxr_step *ensured = step(plan(true, DXR_PLAN_ENSURE), "leia-conversion", DXR_STEP_ITEM);
	CHECK((ensured == nullptr || !dxr_step_needs_work(ensured)));

	// Newer than the catalog: never a downgrade, and said, not passed off as done.
	m.sz[ver] = "9.0.0";
	CHECK(dxr_install_judge(&plan(true), true) == DXR_INSTALL_NOT_FETCHABLE);
}

TEST_CASE("licence acceptance: install <id> of a CURRENT item installs its missing prerequisite (accept later)",
          "[get][terms]")
{
	const std::string body = lc_with_terms(TERMS_URL);
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	m.sz["HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version"] = "0.2.0"; // current
	const std::string accept_v1 = std::string(TERMS_NAME) + "=" + SHA_TERMS_V1;
	const std::string key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";

	SECTION("without the option (every other caller): nothing to do, as before")
	{
		const dxr_plan &p = plan_named(cat, m, "leia-conversion", {}, false);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NOTHING);
		CHECK_FALSE(p.prerequisites_only);
	}
	SECTION("the prerequisite is missing, its licence not accepted: 44, nothing runs")
	{
		const dxr_plan &p = plan_named(cat, m, "leia-conversion", {});
		CHECK(p.needs_acceptance == 1);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NEEDS_ACCEPTANCE);
		REQUIRE(step(p, "leia-conversion", DXR_STEP_EXTERNAL) != nullptr);
		const dxr_step *own = step(p, "leia-conversion", DXR_STEP_ITEM);
		REQUIRE(own != nullptr);
		CHECK_FALSE(dxr_step_needs_work(own)); // the item itself is not reinstalled
	}
	SECTION("accepted: only the prerequisite runs, and the result says so (not \"nothing to do\")")
	{
		const dxr_plan &p = plan_named(cat, m, "leia-conversion", {accept_v1});
		CHECK(p.needs_acceptance == 0);
		CHECK(p.prerequisites_only);
		CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ADMIN);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_PREREQS_ONLY);
		CHECK(std::string(dxr_install_result_word(DXR_INSTALL_PREREQS_ONLY, DXR_GET_OK)) ==
		      "prerequisite_installed");
		CHECK(std::string(dxr_install_result_word(DXR_INSTALL_PREREQS_ONLY, DXR_GET_TERMS_NOT_RECORDED)) ==
		      "prerequisite_installed_unrecorded");
		CHECK(std::string(dxr_install_result_word(DXR_INSTALL_PREREQS_ONLY, DXR_GET_DOWNLOAD)) == "failed");
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(x != nullptr);
		CHECK(dxr_step_needs_work(x));
		CHECK_FALSE(dxr_step_needs_work(step(p, "leia-conversion", DXR_STEP_ITEM)));
		cJSON *doc = cJSON_Parse(json(p).c_str());
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(doc, "prerequisites_only")));
		CHECK(std::string(cJSON_GetObjectItem(prereq_row(doc), "action")->valuestring) == "install");
		cJSON_Delete(doc);
	}
	SECTION("list --json: the current item's row says its missing prerequisite would be installed")
	{
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *lc = row(all, "leia-conversion");
		REQUIRE(lc != nullptr);
		CHECK(std::string(cJSON_GetObjectItem(lc, "state")->valuestring) == "current");
		const cJSON *q = prereq_row(lc);
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(q, "met")));
		CHECK(std::string(cJSON_GetObjectItem(q, "action")->valuestring) == "install");
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(q, "needs_acceptance")));
		cJSON_Delete(all);
	}
	SECTION("a present copy the catalog would replace is NOT replaced for a current item")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.0+207.36565b7";
		m.sz[key + "\\"] = "C:\\Program Files\\LeiaInc\\NeurD";
		m.sz[key + "\\Edition"] = "internal";
		const dxr_plan &p = plan_named(cat, m, "leia-conversion", {accept_v1});
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NOTHING);
		CHECK_FALSE(p.prerequisites_only);
	}
	SECTION("the prerequisite is present: nothing to do")
	{
		m.keys.insert(key);
		m.sz[key + "\\Version"] = "0.5.1-v0.5.1-leia1-DEV+214.4278742";
		m.sz[key + "\\Edition"] = "leia";
		const dxr_plan &p = plan_named(cat, m, "leia-conversion", {});
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NOTHING);
	}
}

// The same item with the `update` rule the generator emits: a present PUBLIC copy of which the
// catalog has a newer build. Reported on the item's row; done only with update_prereqs.
namespace {

const char *UPD_RC6 = "0.5.2-v0.5.2-rc6-QA+228.afbeab2";
const char *UPD_RC8 = "0.5.2-v0.5.2-rc8-QA+231.d5393ea";
const char *UPD_PENDING = "HKLM\\SOFTWARE\\DisplayXR\\Catalog\\PendingUpdates\\Leia conversion runtime";

std::string
lc_with_update(const char *build = UPD_RC8, const char *version = "0.5.2")
{
	cJSON *doc = cJSON_Parse(lc_with_terms(TERMS_URL).c_str());
	REQUIRE(doc != nullptr);
	cJSON *item = cJSON_GetArrayItem(cJSON_GetObjectItem(doc, "items"), 1);
	cJSON *ext = cJSON_GetArrayItem(cJSON_GetObjectItem(item, "requires"), 1);
	cJSON *asset = cJSON_GetObjectItem(cJSON_GetObjectItem(ext, "asset"), dxr_platform());
	REQUIRE(asset != nullptr);
	cJSON_ReplaceItemInObject(asset, "version", cJSON_CreateString(version));
	cJSON *up = cJSON_Parse(R"json({ "files_in": "HKLM\\SOFTWARE\\LeiaInc\\NeurD\\",
	  "when": [ [ { "kind": "registry_sz_equals", "key": "HKLM\\SOFTWARE\\LeiaInc\\NeurD", "value": "Edition", "equals": "leia" } ] ] })json");
	REQUIRE(up != nullptr);
	cJSON_AddStringToObject(up, "build", build);
	cJSON_AddItemToObject(ext, "update", up);
	char *s = cJSON_PrintUnformatted(doc);
	std::string out = s;
	cJSON_free(s);
	cJSON_Delete(doc);
	return out;
}

struct UpdateBox
{
	Machine m;
	const std::string key = "HKLM\\SOFTWARE\\LeiaInc\\NeurD";

	explicit UpdateBox(const char *version = UPD_RC6, const char *edition = "leia")
	{
		m.sz[RT_VER] = "2.71.1";
		m.sz["HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version"] = "0.2.0"; // current
		m.keys.insert(key);
		m.sz[key + "\\Version"] = version;
		m.sz[key + "\\"] = "C:\\Program Files\\LeiaInc\\NeurD";
		if (edition != nullptr) {
			m.sz[key + "\\Edition"] = edition;
		}
	}

	const dxr_plan &
	plan(Cat &cat, bool update, bool accept = true, dxr_plan_mode mode = DXR_PLAN_INSTALL)
	{
		static dxr_acceptance acc;
		REQUIRE(dxr_acceptance_parse((std::string(TERMS_NAME) + "=" + SHA_TERMS_V1).c_str(), &acc));
		dxr_plan &p = fresh_plan();
		dxr_env e = m.env();
		dxr_plan_opts opts = {true, &acc, accept ? 1 : 0, true};
		opts.update_prereqs = update;
		dxr_make_plan(&cat.c, &e, "leia-conversion", nullptr, mode, &opts, &p);
		return p;
	}

	//! Offered on the row, and by the plan. Never one without the other.
	bool
	offered(Cat &cat, std::string *installed = nullptr, bool *incomplete = nullptr)
	{
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *lc = row(all, "leia-conversion");
		REQUIRE(lc != nullptr);
		const cJSON *q = cJSON_GetArrayItem(cJSON_GetObjectItem(lc, "prerequisites"), 0);
		const cJSON *u = cJSON_GetObjectItem(q, "update");
		if (u != nullptr) {
			// The row says so and nothing else about the item changes: an older
			// front end, and the runtime installer's page, read it as before.
			CHECK(std::string(cJSON_GetObjectItem(lc, "state")->valuestring) == "current");
			CHECK(std::string(cJSON_GetObjectItem(q, "action")->valuestring) == "none");
			CHECK(cJSON_IsFalse(cJSON_GetObjectItem(q, "needs_acceptance")));
			CHECK(cJSON_GetObjectItem(lc, "download")->valuedouble == 0);
			CHECK(cJSON_GetObjectItem(u, "size")->valuedouble == LC_RT_SIZE);
			if (installed != nullptr) {
				*installed = cJSON_GetObjectItem(u, "installed")->valuestring;
			}
			if (incomplete != nullptr) {
				*incomplete = cJSON_IsTrue(cJSON_GetObjectItem(u, "incomplete"));
			}
		}
		const bool r = u != nullptr;
		cJSON_Delete(all);
		CHECK((plan(cat, true).todo == 1) == r);
		return r;
	}
};

} // namespace

TEST_CASE("prerequisite update: offered for an older public build, done only when asked for", "[get][update]")
{
	const std::string body = lc_with_update();
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	UpdateBox b;
	std::string installed;
	bool incomplete = true;
	CHECK(b.offered(cat, &installed, &incomplete));
	CHECK(installed == "0.5.2-rc6");
	CHECK_FALSE(incomplete);

	SECTION("asked for: one step, the item itself left alone")
	{
		const dxr_plan &p = b.plan(cat, true);
		CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ADMIN);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_PREREQS_ONLY);
		const dxr_step *x = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(x != nullptr);
		CHECK(x->update);
		CHECK_FALSE(x->replace);
		CHECK(std::string(x->target) == UPD_RC8);
		CHECK(p.prereqs[0].action == DXR_PRE_UPDATE);
		CHECK(text(p).find(std::string(UPD_RC6) + " -> update to " + UPD_RC8) != std::string::npos);
		CHECK(json(p).find("\"prerequisites_only\":true") != std::string::npos);
	}
	SECTION("its licence is asked for first")
	{
		const dxr_plan &p = b.plan(cat, true, false);
		CHECK(dxr_install_judge(&p, false) == DXR_INSTALL_NEEDS_ACCEPTANCE);
		b.m.sz[TERMS_RECORD] = SHA_TERMS_V1;
		CHECK(dxr_install_judge(&b.plan(cat, true, false), true) == DXR_INSTALL_PREREQS_ONLY);
	}
	SECTION("not asked for: every other path leaves it as it is")
	{
		const dxr_plan &p = b.plan(cat, false);
		CHECK(dxr_install_judge(&p, true) == DXR_INSTALL_NOTHING);
		CHECK(text(p).find("update available: 0.5.2-rc6 is installed, the catalog has 0.5.2-rc8") !=
		      std::string::npos);
		// `ensure-for` never, whatever it is given.
		CHECK(step(b.plan(cat, true, true, DXR_PLAN_ENSURE), "leia-conversion", DXR_STEP_EXTERNAL) == nullptr);
		// An install or update of the item itself neither.
		b.m.sz["HKLM\\Software\\DisplayXR\\Plugins\\LeiaConversion\\Version"] = "0.1.0";
		const dxr_plan &q = b.plan(cat, false);
		CHECK(q.todo == 1);
		CHECK(step(q, "leia-conversion", DXR_STEP_EXTERNAL) == nullptr);
	}
	SECTION("an engine or catalog without the rule: as before")
	{
		const std::string old = lc_with_terms(TERMS_URL);
		Cat c(old.c_str());
		CHECK_FALSE(b.offered(c));
	}
}

TEST_CASE("prerequisite update: nothing is offered without an established older public build", "[get][update]")
{
	const std::string body = lc_with_update();
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	SECTION("the same build, another build of it, a newer one, a branch build, no tag, not readable")
	{
		for (const char *v :
		     {UPD_RC8, "0.5.2-v0.5.2-rc8-QA+1.0000000", "0.5.2-v0.5.2-rc9-QA+1.0000000",
		      "0.5.2-v0.5.2+240.0123abc", "0.5.3-v0.5.3-rc1-QA+1.0000000",
		      "0.5.2-fix/gl-offaxis-blur-double+230.d5393ea", "0.5.2+207.36565b7", "0.5.2", "0.5.1"}) {
			INFO(v);
			UpdateBox b(v);
			CHECK_FALSE(b.offered(cat));
		}
		UpdateBox b;
		b.m.sz.erase(b.key + "\\"); // the directory is not known
		CHECK_FALSE(b.offered(cat));
		for (const char *dir : {"C:\\", "NeurD", "%ProgramFiles%\\NeurD"}) {
			b.m.sz[b.key + "\\"] = dir;
			CHECK_FALSE(b.offered(cat));
		}
	}
	SECTION("another edition")
	{
		for (const char *ed : {"L20270908", "oem", "", (const char *)nullptr}) {
			UpdateBox b(UPD_RC6, ed);
			b.m.files.insert("C:\\Program Files\\LeiaInc\\NeurD\\LexActivator.dll");
			CHECK_FALSE(b.offered(cat));
		}
		// Internal: `replace` names it. The update rule adds nothing, so a current item plans nothing.
		UpdateBox b(UPD_RC6, "internal");
		CHECK_FALSE(b.offered(cat));
	}
	SECTION("the machine keeps what it has")
	{
		UpdateBox b;
		b.m.dword["HKLM\\SOFTWARE\\DisplayXR\\Catalog|KeepExistingPrerequisites"] = 1;
		CHECK_FALSE(b.offered(cat));
	}
	SECTION("a catalog that names no build, or another one than its asset")
	{
		for (const auto &w :
		     std::vector<std::pair<const char *, const char *>>{{"0.5.2", "0.5.2"},
		                                                        {"0.5.2-fix/x+230.d5393ea", "0.5.2"},
		                                                        {UPD_RC8, "0.5.1"},
		                                                        {UPD_RC8, "0.5.20"}}) {
			const std::string odd = lc_with_update(w.first, w.second);
			Cat c(odd.c_str());
			UpdateBox b;
			CHECK_FALSE(b.offered(c));
		}
	}
}

TEST_CASE("prerequisite update: one that did not finish is said, and offered again", "[get][update]")
{
	const std::string body = lc_with_update();
	Cat cat(body.c_str());
	bool incomplete = false;
	for (const char *v : {UPD_RC6, UPD_RC8}) { // before or after the installer wrote the version
		INFO(v);
		UpdateBox b(v);
		b.m.sz[UPD_PENDING] = UPD_RC8;
		CHECK(b.offered(cat, nullptr, &incomplete));
		CHECK(incomplete);
		CHECK(text(b.plan(cat, false)).find("did not finish") != std::string::npos);
	}
	// Never a way around the other rules.
	UpdateBox newer("0.5.2-v0.5.2-rc9-QA+1.0000000");
	newer.m.sz[UPD_PENDING] = UPD_RC8;
	CHECK_FALSE(newer.offered(cat));
	UpdateBox oem(UPD_RC8, "L20270908");
	oem.m.sz[UPD_PENDING] = UPD_RC8;
	CHECK_FALSE(oem.offered(cat));
}

TEST_CASE("licence acceptance: unattended passes leave the item out and go on", "[get][terms]")
{
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	const std::string accept_v1 = std::string(TERMS_NAME) + "=" + SHA_TERMS_V1;
	SECTION("install --default: the item is skipped with its reason, the rest of the set is not stopped")
	{
		const std::string body = lc_with_terms(TERMS_URL, SHA_TERMS_V1, R"({"recommended": true})");
		Cat cat(body.c_str());
		REQUIRE(cat.rc == DXR_GET_OK);
		dxr_env e = m.env();
		dxr_plan &p = fresh_plan();
		dxr_plan_opts opts = {true, nullptr, 0};
		dxr_make_default_plan(&cat.c, &e, &opts, &p);
		CHECK(p.needs_acceptance == 0); // nothing that runs needs it ...
		CHECK(p.skipped_for_acceptance == 1);
		const dxr_step *x = step(p, "leia-conversion");
		REQUIRE(x != nullptr);
		CHECK(x->state == DXR_ST_NOT_FETCHABLE);
		CHECK(std::string(x->reason).find("needs acceptance of Leia conversion runtime's licence") !=
		      std::string::npos);
		CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL) == nullptr); // ... and the prerequisite never runs
		REQUIRE(p.n_prereqs >= 1);
		CHECK(p.prereqs[p.n_prereqs - 1].needs_acceptance);
		CHECK(json(p).find("\"needs_acceptance\":true") != std::string::npos);
		CHECK(json(p).find("\"left_out_for_acceptance\":[\"leia-conversion\"]") != std::string::npos);
		// Accepted: in the set.
		dxr_acceptance acc;
		REQUIRE(dxr_acceptance_parse(accept_v1.c_str(), &acc));
		dxr_plan_opts with = {true, &acc, 1};
		dxr_make_default_plan(&cat.c, &e, &with, &p);
		CHECK(p.skipped_for_acceptance == 0);
		const dxr_step *y = step(p, "leia-conversion", DXR_STEP_EXTERNAL);
		REQUIRE(y != nullptr);
		CHECK(dxr_step_needs_work(y));
	}
	SECTION("ensure-for: a DETECTED item whose prerequisite's licence is not accepted is left out")
	{
		const std::string body = lc_with_terms(
		    TERMS_URL, SHA_TERMS_V1,
		    R"({"detect": [{"kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "PANEL"}]})");
		Cat cat(body.c_str());
		REQUIRE(cat.rc == DXR_GET_OK);
		m.edids = {{44048, 16711}};
		const dxr_plan &p = plan_accepting(cat, m, "runtime", DXR_PLAN_ENSURE, {});
		CHECK(p.needs_acceptance == 0); // not needed: does not stop the caller's own install
		const dxr_step *x = step(p, "leia-conversion");
		REQUIRE(x != nullptr);
		CHECK(x->state == DXR_ST_NOT_FETCHABLE);
		CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL) == nullptr);
		// ... but never silently: the caller is told which item was left out, and why.
		CHECK(x->left_for_acceptance);
		CHECK(p.skipped_for_acceptance == 1);
		CHECK(json(p).find("\"left_out_for_acceptance\":[\"leia-conversion\"]") != std::string::npos);
		CHECK(json(p).find("\"needs_acceptance\":true") != std::string::npos);
		const dxr_plan &p2 = plan_accepting(cat, m, "runtime", DXR_PLAN_ENSURE, {accept_v1});
		CHECK(p2.skipped_for_acceptance == 0);
		CHECK(json(p2).find("\"left_out_for_acceptance\":[]") != std::string::npos);
		REQUIRE(step(p2, "leia-conversion", DXR_STEP_EXTERNAL) != nullptr);
		CHECK(dxr_step_needs_work(step(p2, "leia-conversion")));
	}
}

TEST_CASE("external prerequisite: without a `replace` rule a present copy is never replaced")
{
	Cat cat(LC); // the same item, no `replace`
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.71.1";
	m.keys.insert("HKLM\\SOFTWARE\\LeiaInc\\NeurD");
	m.sz["HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Version"] = "0.5.0";
	m.sz["HKLM\\SOFTWARE\\LeiaInc\\NeurD\\Edition"] = "internal";
	dxr_plan &p = plan(cat, m, "leia-conversion", DXR_PLAN_INSTALL, nullptr, true);
	CHECK(step(p, "leia-conversion", DXR_STEP_EXTERNAL) == nullptr);
	REQUIRE(p.n_prereqs == 1);
	CHECK_FALSE(p.prereqs[0].replaceable);
	CHECK(p.prereqs[0].action == DXR_PRE_NONE);
}

TEST_CASE("replace conditions: malformed or unreadable never makes a copy replaceable")
{
	Machine m;
	m.keys.insert("HKLM\\SOFTWARE\\V\\R");
	m.sz["HKLM\\SOFTWARE\\V\\R\\Version"] = "1.0.0";
	m.sz["HKLM\\SOFTWARE\\V\\R\\"] = "C:\\V";
	cJSON *asset = cJSON_Parse(
	    R"json({ "version": "1.0.0", "installed": { "kind": "registry_sz", "path": "HKLM\\SOFTWARE\\V\\R\\Version" } })json");
	auto replaceable = [&](const char *replace) {
		cJSON *ext = cJSON_Parse(replace);
		REQUIRE(ext != nullptr);
		dxr_env e = m.env();
		char inst[64], why[256];
		bool r = dxr_external_replaceable(ext, asset, &e, inst, sizeof(inst), why, sizeof(why));
		cJSON_Delete(ext);
		return r;
	};
	// The positive control: no Edition, no file in the directory.
	CHECK(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Edition" },
	  { "kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\V\\R", "value": "", "file": "x.dll" } ] ] } })json"));
	// An empty group, an unknown kind, a file name with a path, a directory that is not absolute.
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [] ] } })json"));
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [ { "kind": "always" } ] ] } })json"));
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\V\\R", "value": "", "file": "..\\x.dll" } ] ] } })json"));
	m.sz["HKLM\\SOFTWARE\\V\\R\\"] = "%ProgramFiles%\\V";
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "file_absent_in_registry_dir", "key": "HKLM\\SOFTWARE\\V\\R", "value": "", "file": "x.dll" } ] ] } })json"));
	// `registry_value_absent` on a key that is not there is not "absent": nothing is established.
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\V\\Other", "value": "Edition" } ] ] } })json"));
	// `registry_sz_lacks`: holds only when the value reads and lacks the substring (case ignored).
	m.sz["HKLM\\SOFTWARE\\V\\R\\"] = "C:\\V";
	CHECK(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Version", "substring": "-leia" } ] ] } })json"));
	m.sz["HKLM\\SOFTWARE\\V\\R\\Version"] = "1.0.0-v1.0.0-LEIA2-DEV+1.abc";
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Version", "substring": "-leia" } ] ] } })json"));
	m.sz["HKLM\\SOFTWARE\\V\\R\\Version"] = "1.0.0";
	// An unreadable value, an empty or missing substring: never holds.
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Missing", "substring": "-leia" } ] ] } })json"));
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Version", "substring": "" } ] ] } })json"));
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_sz_lacks", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Version" } ] ] } })json"));
	// No `replace`, or an installed version that cannot be read.
	CHECK_FALSE(replaceable(R"json({ })json"));
	m.sz.erase("HKLM\\SOFTWARE\\V\\R\\Version");
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [
	  { "kind": "registry_value_absent", "key": "HKLM\\SOFTWARE\\V\\R", "value": "Edition" } ] ] } })json"));
	cJSON_Delete(asset);
}

TEST_CASE("replace: registry_sz_below, version_from and notice (an older runtime is upgraded)")
{
	Machine m;
	const char *ARP = "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Acme Runtime";
	m.keys.insert(ARP);
	cJSON *asset = cJSON_Parse(
	    R"json({ "version": "1.39.1", "installed": { "kind": "registry_sz", "path": "HKLM\\SOFTWARE\\Acme\\Install\\InstalledVersion" } })json");
	const char *RULE = R"json({ "replace": {
	  "version_from": [ "HKLM\\SOFTWARE\\Acme\\Install\\InstalledVersion",
	                    "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Acme Runtime\\DisplayVersion" ],
	  "notice": "This updates the Acme runtime.",
	  "when": [ [ { "kind": "registry_sz_below",
	                "key": "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Acme Runtime",
	                "value": "DisplayVersion", "below": "1.39.1" } ] ] } })json";
	auto replaceable = [&](const char *rule, std::string *inst_out = nullptr) {
		cJSON *ext = cJSON_Parse(rule);
		REQUIRE(ext != nullptr);
		dxr_env e = m.env();
		char inst[64], why[256];
		bool r = dxr_external_replaceable(ext, asset, &e, inst, sizeof(inst), why, sizeof(why));
		if (inst_out != nullptr) {
			*inst_out = inst;
		}
		cJSON_Delete(ext);
		return r;
	};
	const std::string dv = std::string(ARP) + "\\DisplayVersion";
	std::string inst;
	// An older runtime that predates InstalledVersion: its version comes from the ARP entry.
	m.sz[dv] = "1.34.8";
	CHECK(replaceable(RULE, &inst));
	CHECK(inst == "1.34.8");
	// A build suffix is ignored by the comparison.
	m.sz[dv] = "1.39.0+3847.abcdef";
	CHECK(replaceable(RULE));
	// The same version or newer: never below, never replaced.
	m.sz[dv] = "1.39.1+4000.abc";
	CHECK_FALSE(replaceable(RULE));
	m.sz[dv] = "1.40.0";
	CHECK_FALSE(replaceable(RULE));
	// Unreadable or not a version: nothing is established.
	m.sz[dv] = "unknown";
	CHECK_FALSE(replaceable(RULE));
	m.sz.erase(dv);
	CHECK_FALSE(replaceable(RULE));
	// version_from's first readable entry wins: a newer InstalledVersion vetoes it
	// (the version guard) even if the ARP entry still says older.
	m.sz[dv] = "1.34.8";
	m.sz["HKLM\\SOFTWARE\\Acme\\Install\\InstalledVersion"] = "1.40.0";
	CHECK_FALSE(replaceable(RULE));
	m.sz.erase("HKLM\\SOFTWARE\\Acme\\Install\\InstalledVersion");
	// `below` must itself be a version.
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [ { "kind": "registry_sz_below",
	  "key": "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Acme Runtime",
	  "value": "DisplayVersion", "below": "" } ] ] } })json"));
	// Without version_from, the asset's installed.path is the only source (absent here).
	CHECK_FALSE(replaceable(R"json({ "replace": { "when": [ [ { "kind": "registry_sz_below",
	  "key": "HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Acme Runtime",
	  "value": "DisplayVersion", "below": "1.39.1" } ] ] } })json"));
	cJSON_Delete(asset);
}

TEST_CASE("--assume-runtime: compatibility with a runtime that is about to be installed")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.60.0";                                                    // what the machine has now
	m.dword["HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi|conversion_provider"] = 9; // what THAT runtime implements

	auto listed = [&](const char *id, const char *key) {
		dxr_env e = m.env();
		cJSON *all = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *v = cJSON_GetObjectItem(row(all, id), key);
		std::string out = cJSON_IsString(v)
		                      ? v->valuestring
		                      : (cJSON_IsTrue(v) ? "true" : (cJSON_IsFalse(v) ? "false" : "(absent)"));
		cJSON_Delete(all);
		return out;
	};

	// The runtime installer is laying down 2.70.0: the machine's 2.60.0 and its ABI no longer count.
	m.assume_runtime = "2.70.0";
	m.assume_abi = {{"conversion_provider", 1}, {"input_provider", 1}, {"display_processor", 5}};
	CHECK(listed("runtime", "installed") == "2.70.0");
	CHECK(listed("open-conversion", "compatible") == "true");
	CHECK(listed("acme.depth-pro", "compatible") == "true");
	// Above the item's maximum.
	CHECK(listed("handco.hands", "compatible") == "false");
	CHECK(listed("handco.hands", "incompatible_reason").find("2.69.99") != std::string::npos);

	// An older runtime being installed: below a floor, and it is not going to move.
	m.assume_runtime = "2.50.0";
	CHECK(listed("acme.depth-pro", "compatible") == "false");
	CHECK(listed("acme.depth-pro", "incompatible_reason").find("2.60.0") != std::string::npos);
	CHECK(listed("leia-sr", "compatible") == "false"); // a `requires` floor counts the same
	CHECK(listed("open-conversion", "compatible") == "true");

	// The class ABI of the assumed runtime is the caller's to state.
	m.assume_runtime = "2.70.0";
	m.assume_abi = {{"conversion_provider", 2}};
	CHECK(listed("open-conversion", "compatible") == "false");
	CHECK(listed("open-conversion", "incompatible_reason").find("conversion_provider ABI 1") != std::string::npos);
	// Not stated, and it is exactly the catalog's runtime version: the catalog's runtime item says.
	m.assume_abi.clear();
	CHECK(listed("open-conversion", "compatible") == "true");

	// `plan` takes it too: the runtime is treated as present at that version.
	m.assume_runtime = "2.69.0";
	dxr_plan &p = plan(cat, m, "handco.hands", DXR_PLAN_ENSURE);
	CHECK(std::string(p.steps[0].installed) == "2.69.0");
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK(p.gate == DXR_GET_OK);
}

TEST_CASE("--no-runtime: the runtime is never installed or upgraded")
{
	Cat cat(V2);
	Machine m;

	// The runtime satisfies the item: nothing changes.
	m.sz[RT_VER] = "2.69.0";
	dxr_plan &p = plan(cat, m, "leia_plugin", DXR_PLAN_INSTALL, nullptr, true);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "runtime")->state == DXR_ST_OK);
	CHECK(step(p, "leia-sr")->state == DXR_ST_MISSING);
	CHECK(p.todo == 1);

	// The item needs a newer runtime: refused with 41, and no runtime installer is planned.
	m.sz[RT_VER] = "2.60.0";
	p = plan(cat, m, "leia_plugin", DXR_PLAN_INSTALL, nullptr, true);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(std::string(p.gate_reason).find("--no-runtime") != std::string::npos);
	CHECK(std::string(p.gate_reason).find("2.66.8") != std::string::npos);
	CHECK(std::string(p.gate_reason).find("2.60.0") != std::string::npos);
	CHECK_FALSE(dxr_step_needs_work(step(p, "runtime")));
	// Without the switch the same call upgrades the runtime first.
	p = plan(cat, m, "leia_plugin", DXR_PLAN_INSTALL);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "runtime")->state == DXR_ST_TOO_OLD);

	// No runtime at all.
	m.sz.erase(RT_VER);
	p = plan(cat, m, "browser", DXR_PLAN_ENSURE, nullptr, true);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(std::string(p.gate_reason).find("not installed") != std::string::npos);
	for (int i = 0; i < p.n; i++) {
		CHECK_FALSE((p.steps[i].id == std::string("runtime") && dxr_step_needs_work(&p.steps[i])));
	}

	// Asking for the runtime itself is refused the same way; at the catalog's version it is a no-op.
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL, nullptr, true);
	CHECK(p.gate == DXR_GET_INCOMPATIBLE);
	CHECK(p.todo == 0);
	m.sz[RT_VER] = "2.70.0";
	p = plan(cat, m, "runtime", DXR_PLAN_INSTALL, nullptr, true);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(p.todo == 0);
}

TEST_CASE("install --default: the recommended set plus high-confidence hardware")
{
	Cat cat(V2);
	Machine m;
	m.sz[RT_VER] = "2.70.0";

	// No Leia display: the recommended item only.
	dxr_plan &p = default_plan(cat, m);
	INFO(text(p));
	REQUIRE(p.n == 2);
	CHECK(std::string(p.steps[0].component) == "runtime");
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK(std::string(p.steps[1].component) == "open-conversion");
	CHECK(p.steps[1].state == DXR_ST_MISSING);
	CHECK(std::string(p.steps[1].reason).find("recommended") != std::string::npos);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(p.todo == 1);
	CHECK(p.total_size == 12000000);

	// A low-confidence match selects nothing; a high-confidence one adds the plug-in.
	m.edids = {{1138, 2}};
	CHECK(default_plan(cat, m).todo == 1);
	m.edids = {{44048, 16711}};
	p = default_plan(cat, m);
	CHECK(p.todo == 2);
	REQUIRE(step(p, "leia-sr") != nullptr);
	CHECK(step(p, "leia-sr")->state == DXR_ST_MISSING);
	CHECK(std::string(step(p, "leia-sr")->reason).find("detected") != std::string::npos);
	CHECK(p.total_size == 42000000);
	// It is the same flat plan JSON.
	std::vector<Scanned> s = installer_scan(json(p));
	CHECK(s.size() == (size_t)p.n);

	// Skip-if-current: what is at the catalog's version is not downloaded.
	m.sz["HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version"] = "0.1.1";
	m.sz[LEIA_VER] = "2.23.0";
	p = default_plan(cat, m);
	CHECK(p.todo == 0);
	CHECK(p.total_download == 0);
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "open-conversion")->current);
	// Older than the catalog: brought up to it (this is `install`).
	m.sz[LEIA_VER] = "2.20.0";
	p = default_plan(cat, m);
	CHECK(step(p, "leia-sr")->state == DXR_ST_TOO_OLD);
	CHECK(p.todo == 1);

	// --no-runtime with a runtime too old for the plug-in: the plug-in is skipped
	// with the reason, the rest of the set still installs, and the plan is not refused.
	m.sz.erase(LEIA_VER);
	m.sz.erase("HKLM\\Software\\DisplayXR\\ConversionProviders\\open-conversion\\Version");
	m.sz[RT_VER] = "2.50.0";
	p = default_plan(cat, m, true);
	INFO(text(p));
	CHECK(p.gate == DXR_GET_OK);
	CHECK(step(p, "leia-sr")->state == DXR_ST_INCOMPATIBLE);
	CHECK(std::string(step(p, "leia-sr")->reason).find("--no-runtime") != std::string::npos);
	CHECK(step(p, "open-conversion")->state == DXR_ST_MISSING); // its floor is 2.45.0
	CHECK(p.todo == 1);
	for (int i = 0; i < p.n; i++) {
		CHECK_FALSE((p.steps[i].id == std::string("runtime") && dxr_step_needs_work(&p.steps[i])));
	}
	// Without the switch the runtime is upgraded for the plug-in, and both install.
	p = default_plan(cat, m);
	CHECK(step(p, "runtime")->state == DXR_ST_TOO_OLD);
	CHECK(p.todo == 3);

	// A schema-1 catalog has no recommended flag: only the hardware match is selected.
	Cat v1(V1);
	m.sz[RT_VER] = "2.70.0";
	p = default_plan(v1, m);
	CHECK(p.todo == 1);
	CHECK(step(p, "leia-sr") != nullptr);
	m.edids.clear();
	p = default_plan(v1, m);
	CHECK(p.n == 0);
	CHECK(p.todo == 0);
	CHECK(text(p).find("Nothing to install.") != std::string::npos);
}

TEST_CASE("research items (§5.6.6): never pre-ticked, badged, and installing one builds nothing")
{
	// The model builder as the catalog lists it, plus the two keys a catalog
	// must not give a research item (recommended, a high-confidence detect
	// rule): dxr-get still never selects it on its own.
	std::string body = V2;
	const size_t end = body.rfind("\n ]\n}");
	REQUIRE(end != std::string::npos);
	body.insert(end, R"json(,
  { "id": "open-conversion-model-builder", "class": "model_builder", "registered_id": "open-model-builder",
    "name": "Model builder", "publisher": "displayxr", "version": "1.0.0", "research": true, "recommended": true,
    "license": { "class": "open", "spdx": "BSL-1.0" },
    "detect": [ { "kind": "edid", "man": 44048, "prod": 16711, "confidence": "high", "note": "hostile" } ],
    "assets": { "windows-x64": { "version": "1.0.0", "file": "ModelBuilderSetup-1.0.0.exe", "size": 3000000,
      "sha256": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "urls": ["https://example.invalid/mb.exe"],
      "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registration_row" } } } })json");
	Cat cat(body.c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	m.sz[RT_VER] = "2.70.0";
	m.edids = {{44048, 16711}};
	const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
	REQUIRE(it != nullptr); // a known class
	CHECK(dxr_item_research(it));

	// install --default and the ensure-for hardware pass never pick it.
	dxr_plan &p = default_plan(cat, m);
	INFO(text(p));
	CHECK(step(p, "open-conversion-model-builder") == nullptr);
	CHECK(step(p, "leia-sr") != nullptr); // the same EDID still selects the real plug-in
	p = plan(cat, m, "browser", DXR_PLAN_ENSURE);
	CHECK(step(p, "open-conversion-model-builder") == nullptr);

	// list --json: not recommended, never detected, the badge.
	dxr_env e = m.env();
	cJSON *all = dxr_list_catalog(&cat.c, &e, false, false);
	const cJSON *r = row(all, "open-conversion-model-builder");
	REQUIRE(r != nullptr);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(r, "recommended")));
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "research")));
	CHECK(std::string(cJSON_GetObjectItem(r, "badge")->valuestring) == "Research preview (non-commercial)");
	CHECK(std::string(cJSON_GetObjectItem(r, "detected")->valuestring) == "none");
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(row(all, "leia-sr"), "research")));
	cJSON_Delete(all);

	// Named, it installs: its own installer and nothing else (no model, no
	// other item); the install is recognised by its ModelBuilders row.
	p = plan(cat, m, "open-conversion-model-builder", DXR_PLAN_INSTALL);
	INFO(text(p));
	CHECK(p.gate == DXR_GET_OK);
	CHECK(p.todo == 1);
	for (int i = 0; i < p.n; i++) {
		const std::string id = p.steps[i].id;
		CHECK((id == "open-conversion-model-builder" || id == "runtime"));
	}
	char path[512];
	REQUIRE(dxr_installed_path(it, path, sizeof(path)));
	CHECK(std::string(path) == "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version");
	m.sz[path] = "1.0.0";
	CHECK(plan(cat, m, "open-conversion-model-builder", DXR_PLAN_INSTALL).todo == 0);
}

TEST_CASE("uninstall: what elevation cannot fix is reported before elevation is asked for")
{
	dxr_receipt rs[3] = {receipt("runtime", "2.70.0", SHA_RT), receipt("leia-sr", "2.23.0", SHA_LEIA, "runtime"),
	                     receipt("browser", "1.10.3", SHA_BROWSER)};
	rs[2].uninstall[0] = '\0'; // installed from a catalog entry with no uninstall rule (every schema-1 item)
	snprintf(rs[2].name, sizeof(rs[2].name), "DisplayXR Browser");
	const char *result = nullptr;
	char detail[700];

	for (bool elevated : {false, true}) {
		INFO("elevated: " << elevated);
		// No receipt: 42, elevated or not.
		CHECK(dxr_uninstall_check(nullptr, rs, 3, elevated, &result, detail, sizeof(detail)) ==
		      DXR_GET_NOT_INSTALLED);
		CHECK(std::string(result) == "not_installed");

		// No uninstall command: 43, elevated or not, and the message says what to do instead.
		CHECK(dxr_uninstall_check(&rs[2], rs, 3, elevated, &result, detail, sizeof(detail)) ==
		      DXR_GET_CANNOT_UNINSTALL);
		CHECK(std::string(result) == "no_uninstall_command");
		CHECK(std::string(detail).find("DisplayXR Browser") != std::string::npos);
		CHECK(std::string(detail).find("schema-1") != std::string::npos);
		CHECK(std::string(detail).find("Windows Settings") != std::string::npos);

		// Required by another installed item: 43.
		CHECK(dxr_uninstall_check(&rs[0], rs, 3, elevated, &result, detail, sizeof(detail)) ==
		      DXR_GET_CANNOT_UNINSTALL);
		CHECK(std::string(result) == "required_by_others");
		CHECK(std::string(detail).find("leia-sr") != std::string::npos);
	}

	// Everything else in order: only now does elevation decide.
	CHECK(dxr_uninstall_check(&rs[1], rs, 3, false, &result, detail, sizeof(detail)) == DXR_GET_NEEDS_ADMIN);
	CHECK(std::string(result) == "needs_elevation");
	CHECK(dxr_uninstall_check(&rs[1], rs, 3, true, &result, detail, sizeof(detail)) == DXR_GET_OK);
}

TEST_CASE("several items in one install / uninstall: each judged alone, exit = the first failure")
{
	Cat cat(V2);
	Machine m;

	// The verdict of one item's plan, in the single-item verb's order.
	m.sz[RT_VER] = "2.69.0";
	dxr_plan &work = plan(cat, m, "leia_plugin", DXR_PLAN_INSTALL, nullptr, true);
	REQUIRE(work.todo == 1);
	CHECK(dxr_install_judge(&work, true) == DXR_INSTALL_PROCEED);
	CHECK(dxr_install_judge(&work, false) == DXR_INSTALL_NEEDS_ADMIN);

	m.sz[RT_VER] = "2.60.0"; // needs a newer runtime, and --no-runtime forbids moving it
	dxr_plan &refused = plan(cat, m, "leia_plugin", DXR_PLAN_INSTALL, nullptr, true);
	REQUIRE(refused.gate == DXR_GET_INCOMPATIBLE);
	// Not compatible is answered before elevation is asked for: elevating would not help.
	CHECK(dxr_install_judge(&refused, false) == DXR_INSTALL_INCOMPATIBLE);
	CHECK(dxr_install_judge(&refused, true) == DXR_INSTALL_INCOMPATIBLE);

	m.sz[RT_VER] = "2.70.0";
	dxr_plan &current = plan(cat, m, "runtime", DXR_PLAN_INSTALL, nullptr, true);
	REQUIRE(current.todo == 0);
	CHECK(dxr_install_judge(&current, false) == DXR_INSTALL_NOTHING); // nothing to do needs no elevation

	dxr_plan &unknown = plan(cat, m, "no-such-item", DXR_PLAN_INSTALL, nullptr, true);
	REQUIRE(unknown.gate == DXR_GET_NOT_FETCHABLE);
	// The order deployed callers know: elevation first, then "not fetchable".
	CHECK(dxr_install_judge(&unknown, false) == DXR_INSTALL_NEEDS_ADMIN);
	CHECK(dxr_install_judge(&unknown, true) == DXR_INSTALL_NOT_FETCHABLE);

	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_PROCEED, DXR_GET_OK)) == "installed");
	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_PROCEED, DXR_GET_DOWNLOAD)) == "failed");
	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_NOTHING, DXR_GET_OK)) == "nothing_to_do");
	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_INCOMPATIBLE, DXR_GET_INCOMPATIBLE)) == "incompatible");
	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_NEEDS_ADMIN, DXR_GET_NEEDS_ADMIN)) == "needs_elevation");
	CHECK(std::string(dxr_install_result_word(DXR_INSTALL_NOT_FETCHABLE, DXR_GET_NOT_FETCHABLE)) ==
	      "not_fetchable");

	// The document: one entry per item in the order given, each with its own
	// plan (the single-item `--json` document, unchanged), and the first
	// failure as the exit code. A failed item does not hide the ones after it.
	char *work_js = dxr_plan_json(&work);
	char *refused_js = dxr_plan_json(&refused);
	cJSON *items = cJSON_CreateArray();
	cJSON_AddItemToArray(items, dxr_install_item_json("a", DXR_GET_OK, "installed", work_js));
	cJSON_AddItemToArray(items, dxr_install_item_json("b", DXR_GET_INCOMPATIBLE, "incompatible", refused_js));
	cJSON_AddItemToArray(items, dxr_install_item_json("c", DXR_GET_DOWNLOAD, "failed", nullptr));
	cJSON_AddItemToArray(items, dxr_install_item_json("d", DXR_GET_OK, "installed", work_js));
	int code = -1;
	cJSON *doc = dxr_multi_json(items, &code);
	CHECK(code == DXR_GET_INCOMPATIBLE);
	CHECK(cJSON_GetObjectItem(doc, "exit")->valueint == DXR_GET_INCOMPATIBLE);
	const cJSON *arr = cJSON_GetObjectItem(doc, "items");
	REQUIRE(cJSON_GetArraySize(arr) == 4);
	const cJSON *b = cJSON_GetArrayItem(arr, 1);
	CHECK(std::string(cJSON_GetObjectItem(b, "id")->valuestring) == "b");
	CHECK(std::string(cJSON_GetObjectItem(b, "result")->valuestring) == "incompatible");
	CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(b, "plan"), "gate")->valueint == DXR_GET_INCOMPATIBLE);
	CHECK(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 2), "plan") == nullptr);
	CHECK(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 3), "exit")->valueint == DXR_GET_OK);
	// The embedded plan is the document `install <one item> --json` prints.
	char *again = cJSON_PrintUnformatted(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "plan"));
	cJSON *ref = cJSON_Parse(work_js);
	char *ref_s = cJSON_PrintUnformatted(ref);
	CHECK(std::string(again) == ref_s);
	cJSON_free(again);
	cJSON_free(ref_s);
	cJSON_Delete(ref);
	cJSON_Delete(doc);
	cJSON_free(work_js);
	cJSON_free(refused_js);

	// Nothing failed: exit 0. The uninstall entries are the single-item objects.
	cJSON *un = cJSON_CreateArray();
	cJSON *u = cJSON_CreateObject();
	cJSON_AddStringToObject(u, "id", "a");
	cJSON_AddStringToObject(u, "result", "uninstalled");
	cJSON_AddNumberToObject(u, "exit", DXR_GET_OK);
	cJSON_AddItemToArray(un, u);
	cJSON *undoc = dxr_multi_json(un, &code);
	CHECK(code == DXR_GET_OK);
	cJSON_Delete(undoc);
}

TEST_CASE("dxr-get: no argument and no log line carries a control character", "[get][log]")
{
	CHECK(dxr_arg_ok("leia-sr"));
	CHECK(dxr_arg_ok("C:\\Program Files\\x\\cat.json"));
	CHECK(dxr_arg_ok("caf\xC3\xA9-\xE6\x97\xA5")); // UTF-8 passes
	CHECK(dxr_arg_ok(""));
	CHECK_FALSE(dxr_arg_ok(nullptr));
	// A line feed in an item id would write a second, forged line into the log.
	CHECK_FALSE(dxr_arg_ok("a\nresult: b: 0 installed"));
	CHECK_FALSE(dxr_arg_ok("a\rb"));
	CHECK_FALSE(dxr_arg_ok("a\tb"));
	CHECK_FALSE(dxr_arg_ok("a\x1b[2Jb"));
	CHECK_FALSE(dxr_arg_ok("a\x7f"));
	CHECK_FALSE(dxr_arg_ok("\x01"));

	// What is logged: the message's own line feeds and tabs stay, nothing else does.
	char text[] = "one\ttwo\r\nthree\x1b[31m\x07\x7f caf\xC3\xA9\n";
	const size_t len = strlen(text);
	dxr_log_sanitize(text);
	CHECK(std::string(text) == "one\ttwo?\nthree?[31m?? caf\xC3\xA9\n");
	CHECK(strlen(text) == len);
}

TEST_CASE("dxr-get: the switches that weaken verification exist in a test-root-key build only", "[get][trust]")
{
	dxr_dev_switches sw = {true, true};
	char why[200], ignored[200];

	// The build that ships. Whatever the environment says, nothing is weakened...
	REQUIRE(dxr_dev_switches_resolve(false, false, true, true, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK_FALSE(sw.no_verify_catalog);
	CHECK_FALSE(sw.allow_unsigned);
	CHECK(std::string(ignored).find("DXR_GET_DEV and DXR_GET_ALLOW_UNSIGNED") != std::string::npos);
	REQUIRE(dxr_dev_switches_resolve(false, false, false, true, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK_FALSE(sw.allow_unsigned);
	CHECK(std::string(ignored).find("DXR_GET_ALLOW_UNSIGNED") != std::string::npos);
	REQUIRE(dxr_dev_switches_resolve(false, false, false, false, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK(ignored[0] == '\0');
	// ...and --no-verify-catalog is a usage error, with or without DXR_GET_DEV.
	sw = {true, true};
	CHECK_FALSE(dxr_dev_switches_resolve(false, true, true, true, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK_FALSE(sw.no_verify_catalog);
	CHECK_FALSE(sw.allow_unsigned);
	CHECK(std::string(why).find("test-root-key build") != std::string::npos);
	CHECK_FALSE(dxr_dev_switches_resolve(false, true, false, false, &sw, why, sizeof(why), nullptr, 0));

	// A test-root-key build: as before.
	REQUIRE(dxr_dev_switches_resolve(true, true, true, false, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK(sw.no_verify_catalog);
	CHECK_FALSE(sw.allow_unsigned);
	REQUIRE(dxr_dev_switches_resolve(true, false, false, true, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK_FALSE(sw.no_verify_catalog);
	CHECK(sw.allow_unsigned);
	CHECK(ignored[0] == '\0');
	CHECK_FALSE(
	    dxr_dev_switches_resolve(true, true, false, false, &sw, why, sizeof(why), ignored, sizeof(ignored)));
	CHECK(std::string(why) == "--no-verify-catalog needs DXR_GET_DEV=1");
	CHECK_FALSE(sw.no_verify_catalog);
}

/*
 * ADR-064 step 5: the Linux engine's decisions. The platform is switched for
 * these cases only (dxr_set_platform); the Windows cases above run as the
 * Windows engine.
 */

namespace {

struct LinuxPlatform
{
	LinuxPlatform()
	{
		dxr_set_platform(DXR_PLATFORM_LINUX);
	}
	~LinuxPlatform()
	{
		dxr_set_platform(nullptr);
		dxr_core_allow_file_urls(false);
	}
};

std::string
b64(const uint8_t *p, size_t n)
{
	static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string o;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)p[i] << 16;
		if (i + 1 < n) {
			v |= (uint32_t)p[i + 1] << 8;
		}
		if (i + 2 < n) {
			v |= p[i + 2];
		}
		o += t[(v >> 18) & 63];
		o += t[(v >> 12) & 63];
		o += i + 1 < n ? t[(v >> 6) & 63] : '=';
		o += i + 2 < n ? t[v & 63] : '=';
	}
	return o;
}

//! A throwaway Ed25519 key made from a fixed seed, for these cases only.
struct TestKey
{
	uint8_t sk[64];
	uint8_t pk[32];
	std::string id;
	explicit TestKey(uint8_t fill)
	{
		uint8_t seed[32];
		memset(seed, fill, sizeof(seed));
		crypto_ed25519_key_pair(sk, pk, seed);
		char kid[9];
		dxr_ed25519_key_id(pk, kid);
		id = kid;
	}
	std::string
	pub_b64() const
	{
		return b64(pk, 32);
	}
	std::string
	sign(const std::string &data) const
	{
		uint8_t sig[64];
		crypto_ed25519_sign(sig, sk, (const uint8_t *)data.data(), data.size());
		return b64(sig, 64) + "\n";
	}
	std::string
	signer(const char *key_id = nullptr) const
	{
		return std::string(R"({ "kind": "ed25519", "key_id": ")") + (key_id ? key_id : id.c_str()) +
		       R"(", "public_key": ")" + pub_b64() + R"(" })";
	}
};

//! A schema-2 catalog with one first-party Linux item whose asset names @p asset_key, and two publishers.
std::string
linux_catalog(const std::string &first_party_signers,
              const std::string &other_signers,
              const char *asset_key_id,
              const char *sha = "8888888888888888888888888888888888888888888888888888888888888888",
              const char *extra_asset = "")
{
	return std::string(R"({
 "schema": 2, "serial": 200, "generated": "2026-11-10T00:00:00Z", "expires": "2026-12-10T00:00:00Z",
 "channel": "stable",
 "publishers": {
  "displayxr": { "name": "DisplayXR", "signers": {
    "windows-x64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ],
    "linux-x86_64": [ )") +
	       first_party_signers + R"( ] } },
  "acme": { "name": "Acme", "signers": { "linux-x86_64": [ )" +
	       other_signers + R"( ] } }
 },
 "items": [
  { "id": "open-conversion-model-builder", "class": "model_builder", "registered_id": "open-model-builder",
    "name": "DXR Model Builder", "publisher": "displayxr", "version": "1.2.0", "research": true,
    "assets": {
     "windows-x64": { "version": "1.2.0", "file": "DisplayXRModelBuilderSetup-1.2.0.exe", "size": 100,
      "sha256": "9999999999999999999999999999999999999999999999999999999999999999",
      "urls": ["https://example.invalid/mb.exe"], "signature": { "kind": "authenticode", "signer": "Leia, Inc." },
      "installer": { "kind": "exe", "args": ["/S"], "scope": "machine", "elevation": "required" },
      "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\DisplayXR\\ModelBuilders\\open-model-builder\\Version" } },
     "linux-x86_64": { "version": "1.2.0", "file": "displayxr-model-builder_1.2.0_amd64.deb", "size": 100,
      "sha256": ")" +
	       sha + R"(",
      "urls": ["https://example.invalid/displayxr-model-builder_1.2.0_amd64.deb"],
      "signature": { "kind": "ed25519", "key_id": ")" +
	       asset_key_id + R"(" },
      "installer": { "kind": "deb", "scope": "machine", "elevation": "required" },
      "installed": { "kind": "dpkg", "package": "displayxr-model-builder" },
      "uninstall": { "kind": "package", "name": "displayxr-model-builder" } )" +
	       extra_asset + R"( } } }
 ]
})";
}

const char *
jstr_of(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsString(v) ? v->valuestring : "";
}

//! The model builder's asset for the platform the engine is set to.
const cJSON *
linux_asset(Cat &cat)
{
	const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
	return dxr_item_asset(it);
}

//! A file in a fresh temporary directory, removed with it.
struct TempFile
{
	std::filesystem::path dir, path;
	explicit TempFile(const std::string &data, const char *name = "pkg.deb")
	{
		static int n = 0;
		dir = std::filesystem::temp_directory_path() /
		      ("dxr-get-test-" + std::to_string((long long)NOW) + "-" + std::to_string(n++));
		std::filesystem::create_directories(dir);
		path = dir / name;
		std::ofstream(path, std::ios::binary) << data;
	}
	~TempFile()
	{
		std::error_code ec;
		std::filesystem::remove_all(dir, ec);
	}
};

int
verify(Cat &cat, const TempFile &f, const char *sig, std::string *why = nullptr)
{
	char reason[256] = {0};
	const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
	int r = dxr_asset_verify_detached(&cat.c, it, dxr_item_asset(it), f.path.string().c_str(), sig, reason,
	                                  sizeof(reason));
	if (why != nullptr) {
		*why = reason;
	}
	return r;
}

} // namespace

TEST_CASE("linux: the engine reads its own platform's asset, a deb, and a dpkg version", "[get][linux]")
{
	TestKey k(1);
	{
		// The Windows engine sees the same item through its Windows asset.
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		REQUIRE(cat.rc == DXR_GET_OK);
		CHECK(std::string(jstr_of(linux_asset(cat), "file")) == "DisplayXRModelBuilderSetup-1.2.0.exe");
	}
	LinuxPlatform lp;
	Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
	const cJSON *a = linux_asset(cat);
	REQUIRE(a != nullptr);
	CHECK(std::string(jstr_of(a, "file")) == "displayxr-model-builder_1.2.0_amd64.deb");
	char why[256], path[256];
	CHECK(dxr_asset_check(&cat.c, it, a, nullptr, why, sizeof(why)) == DXR_GET_OK);
	REQUIRE(dxr_installed_path(it, path, sizeof(path)));
	CHECK(std::string(path) == "dpkg:displayxr-model-builder");

	Machine m;
	dxr_plan p = plan(cat, m, "open-conversion-model-builder", DXR_PLAN_INSTALL);
	REQUIRE(p.n == 1);
	CHECK(p.steps[0].state == DXR_ST_MISSING);
	CHECK(p.gate == DXR_GET_OK);
	m.pkgs["displayxr-model-builder"] = "1.2.0";
	p = plan(cat, m, "open-conversion-model-builder", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].state == DXR_ST_OK);
	CHECK(std::string(p.steps[0].installed) == "1.2.0");
	m.pkgs["displayxr-model-builder"] = "1.1.0";
	p = plan(cat, m, "open-conversion-model-builder", DXR_PLAN_INSTALL);
	CHECK(p.steps[0].state == DXR_ST_TOO_OLD);

	// A registry rule never reads on Linux, and the runtime's version is its .deb's.
	char v[64];
	dxr_env e = m.env();
	m.sz["HKLM\\Software\\DisplayXR\\Runtime\\Version"] = "2.70.0";
	CHECK_FALSE(dxr_version_read(&e, "dpkg:displayxr-runtime", v, sizeof(v)));
	m.pkgs["displayxr-runtime"] = "2.73.0";
	REQUIRE(dxr_version_read(&e, "dpkg:displayxr-runtime", v, sizeof(v)));
	CHECK(std::string(v) == "2.73.0");
	CHECK_FALSE(dxr_version_read(&e, "dpkg:Bad Name", v, sizeof(v)));
}

TEST_CASE("linux: installer kind, signature kind and URL scheme", "[get][linux]")
{
	LinuxPlatform lp;
	TestKey k(1);
	char why[256];
	{
		// An exe is a Windows installer: not fetchable here.
		std::string body = linux_catalog(k.signer(), "", k.id.c_str());
		body.replace(body.find(R"("kind": "deb")"), 13, R"("kind": "exe")");
		Cat cat(body.c_str());
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, why, sizeof(why)) ==
		      DXR_GET_NOT_FETCHABLE);
		CHECK(std::string(why).find("installer kind \"exe\"") != std::string::npos);
	}
	{
		// Authenticode means nothing on Linux.
		std::string body = linux_catalog(k.signer(), "", k.id.c_str());
		const std::string from = R"("signature": { "kind": "ed25519", "key_id": ")" + k.id + R"(" })";
		body.replace(body.find(from), from.size(),
		             R"("signature": { "kind": "authenticode", "signer": "Leia, Inc." })");
		Cat cat(body.c_str());
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, why, sizeof(why)) == DXR_GET_VERIFY);
		CHECK(std::string(why).find("unknown signature kind \"authenticode\"") != std::string::npos);
	}
	{
		// No signature at all: never installable (the plan's not_fetchable, as on Windows).
		std::string body = linux_catalog(k.signer(), "", k.id.c_str());
		const std::string from = R"("signature": { "kind": "ed25519", "key_id": ")" + k.id + R"(" },)";
		body.erase(body.find(from), from.size());
		Cat cat(body.c_str());
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, why, sizeof(why)) ==
		      DXR_GET_NOT_FETCHABLE);
		CHECK(std::string(why).find("not signed") != std::string::npos);
	}
	{
		// file:/// only in a test-root-key build.
		std::string body = linux_catalog(k.signer(), "", k.id.c_str());
		const std::string from = "https://example.invalid/displayxr-model-builder_1.2.0_amd64.deb";
		body.replace(body.find(from), from.size(), "file:///tmp/displayxr-model-builder_1.2.0_amd64.deb");
		Cat cat(body.c_str());
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, why, sizeof(why)) ==
		      DXR_GET_NOT_FETCHABLE);
		dxr_core_allow_file_urls(true);
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, why, sizeof(why)) == DXR_GET_OK);
	}
}

TEST_CASE("linux: the detached Ed25519 signature of an asset", "[get][linux][trust]")
{
	LinuxPlatform lp;
	const std::string pkg = "!<arch>\ndebian-binary   a fake package body, any bytes will do\n";
	TestKey k(1), other(2), acme(3);
	TempFile f(pkg);
	std::string why;

	SECTION("good")
	{
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		CHECK(verify(cat, f, k.sign(pkg).c_str(), &why) == DXR_GET_OK);
		CHECK(why == "signed with key " + k.id);
	}
	SECTION("tampered asset")
	{
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		TempFile bad(pkg + "x");
		CHECK(verify(cat, bad, k.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
		CHECK(why.find("does not verify") != std::string::npos);
	}
	SECTION("tampered signature")
	{
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		std::string sig = k.sign(pkg);
		sig[10] = sig[10] == 'A' ? 'B' : 'A';
		CHECK(verify(cat, f, sig.c_str(), &why) == DXR_GET_VERIFY);
		// Not a signature at all, or one with something after it.
		CHECK(verify(cat, f, "not base64 !!", &why) == DXR_GET_VERIFY);
		CHECK(verify(cat, f, (k.sign(pkg) + "AAAA").c_str(), &why) == DXR_GET_VERIFY);
		CHECK(why.find("64-byte") != std::string::npos);
	}
	SECTION("wrong key: signed by a key the catalog does not name for it")
	{
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		CHECK(verify(cat, f, other.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
	}
	SECTION("missing signature")
	{
		Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
		CHECK(verify(cat, f, nullptr, &why) == DXR_GET_VERIFY);
		CHECK(why.find("no detached signature was published") != std::string::npos);
	}
	SECTION("key_id is a label: one that is not its public key's id is refused")
	{
		// The publisher entry claims k's id for other's public key: picked by the
		// label, refused because the recomputed id differs.
		Cat cat(linux_catalog(other.signer(k.id.c_str()), "", k.id.c_str()).c_str());
		CHECK(verify(cat, f, other.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
		CHECK(why.find("public key whose id is " + other.id) != std::string::npos);
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		char r[256];
		CHECK(dxr_asset_check(&cat.c, it, linux_asset(cat), nullptr, r, sizeof(r)) == DXR_GET_VERIFY);
	}
	SECTION("a key delegated to another publisher cannot vouch for this one")
	{
		Cat cat(linux_catalog(k.signer(), acme.signer(), acme.id.c_str()).c_str());
		CHECK(verify(cat, f, acme.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
		CHECK(why.find("not delegated to publisher \"displayxr\"") != std::string::npos);
		// No signer listed for the platform at all: the same refusal.
		Cat none(linux_catalog("", "", k.id.c_str()).c_str());
		CHECK(verify(none, f, k.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
	}
	SECTION("rotation: two listed keys are valid at once, each for what it signed")
	{
		const std::string both = k.signer() + ", " + other.signer();
		Cat old_key(linux_catalog(both, "", k.id.c_str()).c_str());
		CHECK(verify(old_key, f, k.sign(pkg).c_str()) == DXR_GET_OK);
		Cat new_key(linux_catalog(both, "", other.id.c_str()).c_str());
		CHECK(verify(new_key, f, other.sign(pkg).c_str()) == DXR_GET_OK);
		// The asset names the key that must have signed it, not "any listed key".
		CHECK(verify(old_key, f, other.sign(pkg).c_str()) == DXR_GET_VERIFY);
	}
	SECTION("a malformed key id or public key")
	{
		Cat bad_id(linux_catalog(k.signer(), "", "XYZ").c_str());
		CHECK(verify(bad_id, f, k.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
		const std::string broken =
		    R"({ "kind": "ed25519", "key_id": ")" + k.id + R"(", "public_key": "AAAA" })";
		Cat bad_pub(linux_catalog(broken, "", k.id.c_str()).c_str());
		CHECK(verify(bad_pub, f, k.sign(pkg).c_str(), &why) == DXR_GET_VERIFY);
		CHECK(why.find("no valid public_key") != std::string::npos);
	}
}

TEST_CASE("linux: the streamed check equals the one-shot check", "[get][linux][trust]")
{
	TestKey k(7);
	std::string msg(300000, '\0');
	for (size_t i = 0; i < msg.size(); i++) {
		msg[i] = (char)(i * 31 + 7);
	}
	uint8_t sig[64];
	crypto_ed25519_sign(sig, k.sk, (const uint8_t *)msg.data(), msg.size());
	REQUIRE(crypto_ed25519_check(sig, k.pk, (const uint8_t *)msg.data(), msg.size()) == 0);
	dxr_ed25519_stream s;
	dxr_ed25519_stream_init(&s, sig, k.pk);
	for (size_t off = 0; off < msg.size(); off += 4097) {
		dxr_ed25519_stream_update(&s, msg.data() + off, std::min<size_t>(4097, msg.size() - off));
	}
	CHECK(dxr_ed25519_stream_ok(&s));
	dxr_ed25519_stream_init(&s, sig, k.pk);
	dxr_ed25519_stream_update(&s, msg.data(), msg.size() - 1);
	CHECK_FALSE(dxr_ed25519_stream_ok(&s));
	// The key id is the first 8 hex digits of SHA-256(public key): an all-zero key's is known.
	uint8_t zero[32] = {0};
	char kid[9];
	dxr_ed25519_key_id(zero, kid);
	CHECK(std::string(kid) == "66687aad");
}

TEST_CASE("linux: dpkg status database", "[get][linux]")
{
	const char *status =
	    "Package: libfoo\nStatus: install ok installed\nVersion: 1.0\n\n"
	    "Package: displayxr-model-builder\nStatus: deinstall ok config-files\nVersion: 1.0.0\n\n"
	    "Package: displayxr-runtime\nStatus: install ok installed\nPriority: optional\n"
	    "Description: a runtime\n multi-line\n Version: 9.9.9\nVersion: 1:2.73.0-1ubuntu1\n\n"
	    "Package: last-no-newline\nVersion: 3.4.5\nStatus: install ok installed";
	char v[64];
	REQUIRE(dxr_dpkg_status_version(status, strlen(status), "displayxr-runtime", v, sizeof(v)));
	CHECK(std::string(v) == "2.73.0-1ubuntu1"); // epoch dropped; continuation line ignored
	CHECK(dxr_vercmp(v, "2.73.0") == 0);
	REQUIRE(dxr_dpkg_status_version(status, strlen(status), "libfoo", v, sizeof(v)));
	CHECK(std::string(v) == "1.0");
	CHECK_FALSE(dxr_dpkg_status_version(status, strlen(status), "displayxr-model-builder", v, sizeof(v)));
	REQUIRE(dxr_dpkg_status_version(status, strlen(status), "last-no-newline", v, sizeof(v)));
	CHECK(std::string(v) == "3.4.5");
	CHECK_FALSE(dxr_dpkg_status_version(status, strlen(status), "libfo", v, sizeof(v)));
	const char *crlf = "Package: x1\r\nStatus: install ok installed\r\nVersion: 0.1\r\n\r\n";
	REQUIRE(dxr_dpkg_status_version(crlf, strlen(crlf), "x1", v, sizeof(v)));
	CHECK(std::string(v) == "0.1");

	CHECK(dxr_deb_package_ok("displayxr-model-builder"));
	CHECK(dxr_deb_package_ok("libstdc++6"));
	CHECK_FALSE(dxr_deb_package_ok("Upper"));
	CHECK_FALSE(dxr_deb_package_ok("-dash"));
	CHECK_FALSE(dxr_deb_package_ok("a b"));
	CHECK_FALSE(dxr_deb_package_ok("x;rm"));
	CHECK_FALSE(dxr_deb_package_ok("a"));
}

TEST_CASE("linux: receipt document, uninstall rule and list --installed", "[get][linux]")
{
	LinuxPlatform lp;
	dxr_receipt r = {};
	snprintf(r.id, sizeof(r.id), "open-conversion-model-builder");
	snprintf(r.name, sizeof(r.name), "DXR Model Builder");
	snprintf(r.item_class, sizeof(r.item_class), "model_builder");
	snprintf(r.publisher, sizeof(r.publisher), "displayxr");
	snprintf(r.version, sizeof(r.version), "1.2.0");
	snprintf(r.uninstall, sizeof(r.uninstall), "apt-get remove -y displayxr-model-builder");
	snprintf(r.version_path, sizeof(r.version_path), "dpkg:displayxr-model-builder");
	char *json = dxr_receipt_to_json(&r);
	REQUIRE(json != nullptr);
	CHECK(std::string(json).find("\"UninstallCommand\"") != std::string::npos);
	dxr_receipt back;
	REQUIRE(dxr_receipt_from_json(json, strlen(json), r.id, &back));
	CHECK(std::string(back.version_path) == r.version_path);
	CHECK(std::string(back.uninstall) == r.uninstall);
	CHECK(std::string(back.id) == r.id);
	cJSON_free(json);
	CHECK_FALSE(dxr_receipt_from_json("{\"Name\":\"x\"}", 12, "x", &back)); // no Version
	CHECK_FALSE(dxr_receipt_from_json("[1]", 3, "x", &back));

	// The uninstall command is derived from the rule and taken back only in that exact form.
	TestKey k(1);
	Cat cat(linux_catalog(k.signer(), "", k.id.c_str()).c_str());
	char cmd[256], pkg[128];
	REQUIRE(dxr_package_uninstall_command(linux_asset(cat), cmd, sizeof(cmd)));
	CHECK(std::string(cmd) == "apt-get remove -y displayxr-model-builder");
	REQUIRE(dxr_package_of_uninstall_command(cmd, pkg, sizeof(pkg)));
	CHECK(std::string(pkg) == "displayxr-model-builder");
	CHECK_FALSE(dxr_package_of_uninstall_command("apt-get remove -y foo; rm -rf /", pkg, sizeof(pkg)));
	CHECK_FALSE(dxr_package_of_uninstall_command("apt-get purge -y foo", pkg, sizeof(pkg)));
	CHECK_FALSE(dxr_package_of_uninstall_command("C:\\uninst.exe /S", pkg, sizeof(pkg)));

	// list --installed reads the version where the receipt says: dpkg.
	Machine m;
	dxr_env e = m.env();
	cJSON *arr = dxr_list_receipts(&e, &r, 1);
	CHECK(cJSON_IsNull(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "installed")));
	cJSON_Delete(arr);
	m.pkgs["displayxr-model-builder"] = "1.2.0";
	arr = dxr_list_receipts(&e, &r, 1);
	CHECK(std::string(cJSON_GetObjectItem(cJSON_GetArrayItem(arr, 0), "installed")->valuestring) == "1.2.0");
	cJSON_Delete(arr);

	// Without a receipt, the message names the package manager, not Windows Settings.
	const char *result = nullptr;
	char detail[700];
	CHECK(dxr_uninstall_check(nullptr, nullptr, 0, true, &result, detail, sizeof(detail)) == DXR_GET_NOT_INSTALLED);
	CHECK(std::string(detail).find("apt remove") != std::string::npos);
}

TEST_CASE("linux: file_exists takes the path shape of its own platform", "[get][linux]")
{
	Machine m;
	m.files.insert("/opt/immersity/neurd-runtime");
	m.files.insert("C:\\Windows\\System32\\kernel32.dll");
	const char *rules_json = R"([{ "kind": "file_exists", "path": "/opt/immersity/neurd-runtime" }])";
	const char *win_json = R"([{ "kind": "file_exists", "path": "C:\\Windows\\System32\\kernel32.dll" }])";
	const char *dots_json = R"([{ "kind": "file_exists", "path": "/opt/../opt/immersity/neurd-runtime" }])";
	cJSON *posix = cJSON_Parse(rules_json), *win = cJSON_Parse(win_json), *dots = cJSON_Parse(dots_json);
	char why[256];
	dxr_env e = m.env();
	CHECK_FALSE(dxr_detect_rules(posix, &e, false, why, sizeof(why))); // the Windows engine
	CHECK(dxr_detect_rules(win, &e, false, why, sizeof(why)));
	{
		LinuxPlatform lp;
		CHECK(dxr_detect_rules(posix, &e, false, why, sizeof(why)));
		CHECK_FALSE(dxr_detect_rules(win, &e, false, why, sizeof(why)));
		CHECK_FALSE(dxr_detect_rules(dots, &e, false, why, sizeof(why)));
	}
	cJSON_Delete(posix);
	cJSON_Delete(win);
	cJSON_Delete(dots);
}

TEST_CASE("linux: a deb asset's package rules (name tie, runtime, .deb)", "[get][linux][trust]")
{
	LinuxPlatform lp;
	TestKey k(1);
	char why[256];
	auto check = [&](const std::string &body, const char *file_pkg = nullptr) {
		Cat cat(body.c_str());
		REQUIRE(cat.rc == DXR_GET_OK);
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		return dxr_deb_asset_rules(it, dxr_item_asset(it), file_pkg, why, sizeof(why));
	};
	auto with = [&](const std::string &from, const std::string &to) {
		std::string body = linux_catalog(k.signer(), "", k.id.c_str());
		const size_t at = body.find(from);
		REQUIRE(at != std::string::npos);
		return body.replace(at, from.size(), to);
	};
	const std::string base = linux_catalog(k.signer(), "", k.id.c_str());
	CHECK(check(base) == DXR_GET_OK);
	CHECK(check(base, "displayxr-model-builder") == DXR_GET_OK);

	// The downloaded file must be the package the catalog names.
	CHECK(check(base, "displayxr-something-else") == DXR_GET_VERIFY);
	CHECK(std::string(why).find("not the catalog's") != std::string::npos);

	// uninstall removes exactly what installed installs.
	CHECK(check(with(R"("name": "displayxr-model-builder")", R"("name": "libc6")")) == DXR_GET_VERIFY);
	CHECK(std::string(why).find("does not remove the package it installs") != std::string::npos);

	// The runtime's own package, under an item that is not the runtime.
	const std::string rt = with(R"("package": "displayxr-model-builder")", R"("package": "displayxr-runtime")");
	std::string rt2 = rt;
	const std::string mb_name = R"("name": "displayxr-model-builder")";
	rt2.replace(rt2.find(mb_name), mb_name.size(), R"("name": "displayxr-runtime")");
	CHECK(check(rt2) == DXR_GET_VERIFY);
	CHECK(std::string(why).find("runtime's own package") != std::string::npos);
	{
		Cat cat(rt2.c_str());
		const cJSON *it = dxr_item_find(&cat.c, "open-conversion-model-builder");
		CHECK(dxr_asset_check(&cat.c, it, dxr_item_asset(it), nullptr, why, sizeof(why)) == DXR_GET_VERIFY);
		char cmd[128];
		CHECK(dxr_package_uninstall_command(dxr_item_asset(it), cmd, sizeof(cmd))); // the name tie holds here
	}

	// file must end in .deb.
	CHECK(check(with("displayxr-model-builder_1.2.0_amd64.deb\",", "displayxr-model-builder_1.2.0_amd64.tar\",")) ==
	      DXR_GET_VERIFY);
	CHECK(std::string(why).find("must end in .deb") != std::string::npos);

	// The recorded uninstall command is not derived from a rule that removes another package.
	{
		Cat cat(with(R"("name": "displayxr-model-builder")", R"("name": "libc6")").c_str());
		char cmd[128];
		CHECK_FALSE(dxr_package_uninstall_command(linux_asset(cat), cmd, sizeof(cmd)));
	}
}

TEST_CASE("linux: dpkg `hold ok installed` is installed", "[get][linux]")
{
	const char *status =
	    "Package: held\nStatus: hold ok installed\nVersion: 4.5.6\n\n"
	    "Package: going\nStatus: deinstall ok installed\nVersion: 1.0\n\n"
	    "Package: half\nStatus: install ok half-installed\nVersion: 2.0\n\n"
	    "Package: gone\nStatus: deinstall ok config-files\nVersion: 3.0\n";
	char v[64];
	REQUIRE(dxr_dpkg_status_version(status, strlen(status), "held", v, sizeof(v)));
	CHECK(std::string(v) == "4.5.6");
	CHECK(dxr_dpkg_status_version(status, strlen(status), "going", v, sizeof(v)));
	CHECK_FALSE(dxr_dpkg_status_version(status, strlen(status), "half", v, sizeof(v)));
	CHECK_FALSE(dxr_dpkg_status_version(status, strlen(status), "gone", v, sizeof(v)));
}

/*
 * The `probe` detect kind (dxr-get.md § Detection): a vendor-signed program
 * run to ask the hardware, only when no cheaper rule of the item matched.
 */

namespace {

#define SHA_PROBE "abababababababababababababababababababababababababababababababab"
#define SHA_PROBE_ARM "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd"

const char *SR_RULE =
    R"({ "kind": "registry_dword_min", "key": "HKLM\\SOFTWARE\\Dimenco\\Simulated Reality", "value": "NConnectedDevices", "min": 1, "confidence": "high", "note": "SR platform reports a connected SR device" })";

const char *EDID_LOW = R"({ "kind": "edid", "man": 1138, "prod": 2, "confidence": "low", "note": "generic" } ])";

std::string
probe_rule(const char *confidence = "high", const std::string &extra_assets = "", const char *timeout = "15")
{
	return std::string(R"({ "kind": "probe", "version": "1.0.0", "timeout_s": )") + timeout +
	       R"(, "confidence": ")" + confidence + R"(", "note": "display probe",
	  "assets": {
	   "windows-x64": { "file": "leiasr-probe-win64.exe", "size": 400000, "sha256": ")" SHA_PROBE R"(",
	     "urls": ["https://example.invalid/leiasr-probe-win64.exe"],
	     "signature": { "kind": "authenticode", "signer": "Leia, Inc." } },
	   "windows-arm64": { "file": "leiasr-probe-winarm64.exe", "size": 400000, "sha256": ")" SHA_PROBE_ARM R"(",
	     "urls": ["https://example.invalid/leiasr-probe-winarm64.exe"],
	     "signature": { "kind": "authenticode", "signer": "Leia, Inc." } },
	   "macos-arm64": { "file": "leiasr-probe-macos-universal.zip", "size": 400000, "sha256": ")" SHA_PROBE R"(",
	     "urls": ["https://example.invalid/leiasr-probe-macos-universal.zip"], "archive": "zip",
	     "signature": { "kind": "developer_id" } } )" +
	       extra_assets + R"( } })";
}

//! V2 with the leia-sr item's detect list = its EDID rules (+ the SR registry rule) + @p probe.
std::string
v2_with_probe(const std::string &probe, bool arm64_signer = true, bool sr_rule = true)
{
	std::string s = V2;
	const std::string edid_low = EDID_LOW;
	size_t at = s.find(edid_low);
	REQUIRE(at != std::string::npos);
	s.replace(at, edid_low.size(),
	          edid_low.substr(0, edid_low.size() - 1) + ", " + (sr_rule ? std::string(SR_RULE) + ", " : "") +
	              probe + " ]");
	if (arm64_signer) {
		// The arm64 Authenticode signer, delegated like the x64 one.
		const std::string pub =
		    R"("displayxr": { "name": "DisplayXR", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ] } })";
		at = s.find(pub);
		REQUIRE(at != std::string::npos);
		s.replace(
		    at, pub.size(),
		    R"("displayxr": { "name": "DisplayXR", "signers": { "windows-x64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ], "windows-arm64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ] } })");
	}
	return s;
}

const char *FOUND_OUT =
    R"({"schema":1,"probe":"1.0.0","leia":true,"busy":false,"devices":[{"vid":"354B","pid":"0116","port":"COM5","serial":"SN123","product_code":"D1","fw":"3.16.68","identified":true}]})";

//! A Machine whose probe callback answers @p answer and counts its calls.
struct ProbeMachine : Machine
{
	int calls = 0;
	dxr_probe_outcome answer = DXR_PROBE_FOUND;

	dxr_env
	env_with_probe()
	{
		dxr_env e = env();
		e.user = this;
		e.probe = [](void *u, const dxr_catalog *, const cJSON *, const cJSON *, dxr_probe_result *out) {
			auto *pm = static_cast<ProbeMachine *>(u);
			pm->calls++;
			memset(out, 0, sizeof(*out));
			if (pm->answer == DXR_PROBE_FOUND) {
				dxr_probe_parse_output(FOUND_OUT, strlen(FOUND_OUT), false, false, 0, out);
			} else {
				out->outcome = pm->answer;
			}
		};
		return e;
	}
};

//! Fake OS seam for dxr_probe_evaluate.
struct FakeOps
{
	int fetches = 0, runs = 0;
	int fetch_rc = DXR_GET_OK, run_rc = DXR_GET_OK;
	std::string fetched_platform, run_signer;
	std::string output = FOUND_OUT;
	int exit_code = 0;
	bool timed_out = false;
	unsigned timeout_ms = 0;

	dxr_probe_ops
	ops(bool native_arm64 = false)
	{
		dxr_probe_ops o = {};
		o.user = this;
		o.native_arm64 = native_arm64;
		o.fetch = [](void *u, const dxr_catalog *, const cJSON *, const cJSON *, const char *platform,
		             char *reason, size_t rs) {
			auto *f = static_cast<FakeOps *>(u);
			f->fetches++;
			f->fetched_platform = platform;
			snprintf(reason, rs, "%s", f->fetch_rc == DXR_GET_OK ? "" : "offline");
			return f->fetch_rc;
		};
		o.run = [](void *u, const cJSON *, const char *signer, unsigned timeout_ms, char *out, size_t max_out,
		           size_t *out_len, bool *truncated, bool *timed_out, int *exit_code, char *reason, size_t rs) {
			auto *f = static_cast<FakeOps *>(u);
			f->runs++;
			f->run_signer = signer ? signer : "";
			f->timeout_ms = timeout_ms;
			if (f->run_rc != DXR_GET_OK) {
				snprintf(reason, rs, "cannot start");
				return f->run_rc;
			}
			// What the OS seam does: at most max_out bytes, more = truncated.
			const size_t n = std::min(f->output.size(), max_out);
			memcpy(out, f->output.data(), n);
			*out_len = n;
			*truncated = f->output.size() > max_out;
			*timed_out = f->timed_out;
			*exit_code = f->exit_code;
			return (int)DXR_GET_OK;
		};
		return o;
	}
};

dxr_probe_result
parse_out(const std::string &out, int code, bool truncated = false, bool timed_out = false)
{
	dxr_probe_result r;
	memset(&r, 0, sizeof(r));
	dxr_probe_parse_output(out.data(), out.size(), truncated, timed_out, code, &r);
	return r;
}

const cJSON *
leia_probe_rule(Cat &cat)
{
	const cJSON *it = dxr_item_find(&cat.c, "leia-sr");
	const cJSON *r;
	cJSON_ArrayForEach(r, cJSON_GetObjectItem(it, "detect"))
	{
		const cJSON *k = cJSON_GetObjectItem(r, "kind");
		if (cJSON_IsString(k) && strcmp(k->valuestring, "probe") == 0) {
			return r;
		}
	}
	return nullptr;
}

//! Evaluate the leia-sr item's probe rule of @p cat with @p f.
dxr_probe_result
evaluate(Cat &cat, FakeOps &f, bool native_arm64 = false)
{
	dxr_probe_result r;
	dxr_probe_ops o = f.ops(native_arm64);
	dxr_probe_evaluate(&cat.c, dxr_item_find(&cat.c, "leia-sr"), leia_probe_rule(cat), &o, &r);
	return r;
}

std::string
one_asset_rule(const char *platform, const std::string &body)
{
	return std::string(R"({ "kind": "probe", "confidence": "high", "assets": { ")") + platform + R"(": { )" + body +
	       " } } }";
}

} // namespace

TEST_CASE("probe: a catalog with a probe rule reads the same to an engine that does not know the kind", "[get][probe]")
{
	// An engine from before this kind evaluates an item's rules with
	// dxr_detect_rules alone (no dxr_detect_item, no env.probe): the probe
	// rule is an unknown kind, skipped, and the other rules still count.
	Cat cat(v2_with_probe(probe_rule()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	const cJSON *it = dxr_item_find(&cat.c, "leia-sr");
	REQUIRE(it != nullptr);
	Machine m;
	dxr_env e = m.env(); // no probe callback, as an older engine
	char why[256];
	const cJSON *rules = cJSON_GetObjectItem(it, "detect");
	CHECK_FALSE(dxr_detect_rules(rules, &e, true, why, sizeof(why)));
	CHECK_FALSE(dxr_detect_rules(rules, &e, false, why, sizeof(why)));
	m.edids = {{44048, 16711}};
	CHECK(dxr_detect_rules(rules, &e, true, why, sizeof(why)));
	CHECK(std::string(why).find("DELL_8K32") != std::string::npos);
	// Without a probe callback, the plan is the one made from the catalog without the rule.
	Cat plain(v2_with_probe(std::string(SR_RULE)).c_str());
	Machine none;
	none.sz[RT_VER] = "2.70.0";
	CHECK(json(plan(cat, none, "browser", DXR_PLAN_ENSURE)) == json(plan(plain, none, "browser", DXR_PLAN_ENSURE)));
	m.sz[RT_VER] = "2.70.0";
	CHECK(json(plan(cat, m, "browser", DXR_PLAN_ENSURE)) == json(plan(plain, m, "browser", DXR_PLAN_ENSURE)));
}

TEST_CASE("probe: rule parsing", "[get][probe]")
{
	auto parse = [](const std::string &s, dxr_probe_rule *pr) {
		cJSON *j = cJSON_Parse(s.c_str());
		REQUIRE(j != nullptr);
		bool ok = dxr_probe_rule_parse(j, pr);
		cJSON_Delete(j);
		return ok;
	};
	dxr_probe_rule pr;
	REQUIRE(parse(probe_rule(), &pr));
	CHECK(pr.high);
	CHECK(pr.timeout_s == 15);
	CHECK(parse(probe_rule("low", "", "30"), &pr));
	CHECK_FALSE(pr.high);
	CHECK(pr.timeout_s == 30);
	CHECK(parse(R"({"kind":"probe","assets":{}})", &pr));
	CHECK(pr.timeout_s == DXR_PROBE_TIMEOUT_DEFAULT_S);
	CHECK_FALSE(parse(probe_rule("high", "", "0"), &pr));
	CHECK_FALSE(parse(probe_rule("high", "", "61"), &pr));
	CHECK_FALSE(parse(probe_rule("high", "", "1.5"), &pr));
	CHECK_FALSE(parse(probe_rule("high", "", "\"15\""), &pr));
	CHECK_FALSE(parse(R"({"kind":"probe"})", &pr));
	CHECK_FALSE(parse(R"({"kind":"probe","assets":[]})", &pr));
	CHECK_FALSE(parse(R"({"kind":"edid","assets":{}})", &pr));
}

TEST_CASE("probe: cheap rules first, the probe only when none matched", "[get][probe]")
{
	Cat cat(v2_with_probe(probe_rule()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	const cJSON *it = dxr_item_find(&cat.c, "leia-sr");
	char why[256];

	SECTION("a high EDID match: the probe never runs")
	{
		ProbeMachine m;
		m.edids = {{44048, 16711}};
		dxr_env e = m.env_with_probe();
		CHECK(dxr_detect_item(&cat.c, it, &e, true, why, sizeof(why)));
		CHECK(std::string(why).find("EDID") != std::string::npos);
		CHECK(dxr_detect_item(&cat.c, it, &e, false, why, sizeof(why)));
		CHECK(m.calls == 0);
	}
	SECTION("the SR platform's connected-device count: the probe never runs")
	{
		ProbeMachine m;
		m.dword["HKLM\\SOFTWARE\\Dimenco\\Simulated Reality|NConnectedDevices"] = 1;
		dxr_env e = m.env_with_probe();
		CHECK(dxr_detect_item(&cat.c, it, &e, true, why, sizeof(why)));
		CHECK(dxr_detect_item(&cat.c, it, &e, false, why, sizeof(why)));
		CHECK(m.calls == 0);
	}
	SECTION("nothing else matched: the probe runs and its answer is the evidence")
	{
		ProbeMachine m;
		dxr_env e = m.env_with_probe();
		CHECK(dxr_detect_item(&cat.c, it, &e, true, why, sizeof(why)));
		CHECK(m.calls == 1);
		const std::string w = why;
		CHECK(w.find("D1") != std::string::npos);
		CHECK(w.find("SN123") != std::string::npos);
		CHECK(w.find("354B:0116") != std::string::npos);
		CHECK(w.find("high confidence") != std::string::npos);
	}
	SECTION("a low-confidence match does not stop the high pass from probing")
	{
		ProbeMachine m;
		m.edids = {{1138, 2}}; // the generic low rule
		dxr_env e = m.env_with_probe();
		CHECK(dxr_detect_item(&cat.c, it, &e, true, why, sizeof(why)));
		CHECK(m.calls == 1);
	}
	SECTION("the probe answers anything but found: no match")
	{
		for (dxr_probe_outcome o : {DXR_PROBE_NONE, DXR_PROBE_BUSY, DXR_PROBE_FAILED, DXR_PROBE_TIMEOUT,
		                            DXR_PROBE_BAD_OUTPUT, DXR_PROBE_UNAVAILABLE}) {
			ProbeMachine m;
			m.answer = o;
			dxr_env e = m.env_with_probe();
			CHECK_FALSE(dxr_detect_item(&cat.c, it, &e, true, why, sizeof(why)));
			CHECK(why[0] == '\0');
		}
	}
	SECTION("a low-confidence probe rule is not run for a high-only question")
	{
		Cat low(v2_with_probe(probe_rule("low")).c_str());
		ProbeMachine m;
		dxr_env e = m.env_with_probe();
		const cJSON *li = dxr_item_find(&low.c, "leia-sr");
		CHECK_FALSE(dxr_detect_item(&low.c, li, &e, true, why, sizeof(why)));
		CHECK(m.calls == 0);
		CHECK(dxr_detect_item(&low.c, li, &e, false, why, sizeof(why)));
		CHECK(std::string(why).find("low confidence") != std::string::npos);
	}
	SECTION("dxr_detect_rules (external prerequisites) never runs a probe")
	{
		ProbeMachine m;
		dxr_env e = m.env_with_probe();
		CHECK_FALSE(dxr_detect_rules(cJSON_GetObjectItem(it, "detect"), &e, true, why, sizeof(why)));
		CHECK(m.calls == 0);
	}
	SECTION("ensure-for and list act on a probe's positive evidence")
	{
		ProbeMachine m;
		m.sz[RT_VER] = "2.70.0";
		dxr_env e = m.env_with_probe();
		dxr_plan p;
		dxr_plan_opts opts = {false};
		dxr_make_plan(&cat.c, &e, "browser", nullptr, DXR_PLAN_ENSURE, &opts, &p);
		const dxr_step *s = step(p, "leia-sr");
		REQUIRE(s != nullptr);
		CHECK(std::string(s->reason).find("detected: probe") != std::string::npos);
		cJSON *l = dxr_list_catalog(&cat.c, &e, false, false);
		const cJSON *lr = row(l, "leia-sr");
		REQUIRE(lr != nullptr);
		CHECK(std::string(cJSON_GetObjectItem(lr, "detected")->valuestring) == "high");
		cJSON_Delete(l);
	}
}

TEST_CASE("probe: what its output means", "[get][probe]")
{
	SECTION("found")
	{
		dxr_probe_result r = parse_out(FOUND_OUT, 0);
		CHECK(r.outcome == DXR_PROBE_FOUND);
		REQUIRE(r.n_devices == 1);
		CHECK(std::string(r.devices[0].product_code) == "D1");
		CHECK(std::string(r.devices[0].port) == "COM5");
		CHECK(r.devices[0].identified);
		CHECK(std::string(r.version) == "1.0.0");
	}
	SECTION("found, identity not read: still a match, named by VID:PID")
	{
		dxr_probe_result r = parse_out(
		    R"({"schema":1,"probe":"1.0.0","leia":true,"busy":false,"devices":[{"vid":"354B","pid":"0116","port":"/dev/ttyACM0","serial":"","product_code":"","fw":"","identified":false}]})",
		    0);
		CHECK(r.outcome == DXR_PROBE_FOUND);
		REQUIRE(r.n_devices == 1);
		CHECK_FALSE(r.devices[0].identified);
		char why[256];
		dxr_probe_evidence(&r, nullptr, true, why, sizeof(why));
		CHECK(std::string(why).find("354B:0116 (identity not read)") != std::string::npos);
	}
	SECTION("none")
	{
		dxr_probe_result r =
		    parse_out(R"({"schema":1,"probe":"1.0.0","leia":false,"busy":false,"devices":[]})", 1);
		CHECK(r.outcome == DXR_PROBE_NONE);
		CHECK(r.exit_code == 1);
	}
	SECTION("busy: by exit code, by the field, or with nothing readable")
	{
		const char *busy = R"({"schema":1,"probe":"1.0.0","busy":true,"leia":null,"devices":[]})";
		CHECK(parse_out(busy, 2).outcome == DXR_PROBE_BUSY);
		CHECK(parse_out(busy, 0).outcome == DXR_PROBE_BUSY);
		CHECK(parse_out("", 2).outcome == DXR_PROBE_BUSY);
	}
	SECTION("error and contradictions are failures")
	{
		CHECK(parse_out(R"({"schema":1,"probe":"1.0.0","leia":null,"busy":false,"devices":[]})", 3).outcome ==
		      DXR_PROBE_FAILED);
		CHECK(parse_out(R"({"schema":1,"leia":false,"devices":[]})", 0).outcome == DXR_PROBE_FAILED);
		CHECK(parse_out(R"({"schema":1,"leia":true,"devices":[]})", 1).outcome == DXR_PROBE_FAILED);
		CHECK(parse_out(FOUND_OUT, 7).outcome == DXR_PROBE_FAILED);
		CHECK(parse_out(FOUND_OUT, -1).outcome == DXR_PROBE_FAILED); // stopped by a signal
	}
	SECTION("garbage, another schema, an array, a cut document: bad output")
	{
		CHECK(parse_out("hello", 0).outcome == DXR_PROBE_BAD_OUTPUT);
		CHECK(parse_out("", 0).outcome == DXR_PROBE_BAD_OUTPUT);
		CHECK(parse_out(R"({"schema":2,"leia":true})", 0).outcome == DXR_PROBE_BAD_OUTPUT);
		CHECK(parse_out(R"([1,2])", 0).outcome == DXR_PROBE_BAD_OUTPUT);
		CHECK(parse_out(std::string(FOUND_OUT).substr(0, 40), 0).outcome == DXR_PROBE_BAD_OUTPUT);
	}
	SECTION("oversize: bad output, whatever it said")
	{
		CHECK(parse_out(FOUND_OUT, 0, true).outcome == DXR_PROBE_BAD_OUTPUT);
		const std::string big(DXR_PROBE_MAX_OUTPUT + 1, ' ');
		CHECK(parse_out(big, 0).outcome == DXR_PROBE_BAD_OUTPUT);
	}
	SECTION("timeout: stopped, no exit code")
	{
		dxr_probe_result r = parse_out(FOUND_OUT, 0, false, true);
		CHECK(r.outcome == DXR_PROBE_TIMEOUT);
		CHECK(r.exit_code == -1);
	}
	SECTION("at most DXR_PROBE_MAX_DEVICES devices; control characters are taken out")
	{
		std::string many = R"({"schema":1,"leia":true,"devices":[)";
		for (int i = 0; i < 20; i++) {
			many += std::string(i ? "," : "") +
			        R"({"vid":"354B","pid":"0116","serial":"a\nb\u001bc","identified":true})";
		}
		many += "]}";
		dxr_probe_result r = parse_out(many, 0);
		CHECK(r.outcome == DXR_PROBE_FOUND);
		CHECK(r.n_devices == DXR_PROBE_MAX_DEVICES);
		CHECK(std::string(r.devices[0].serial).find('\n') == std::string::npos);
		CHECK(std::string(r.devices[0].serial).find('\x1b') == std::string::npos);
	}
	SECTION("detect --json shape")
	{
		dxr_probe_result r = parse_out(FOUND_OUT, 0);
		cJSON *j = dxr_probe_result_json(&r);
		CHECK(cJSON_IsTrue(cJSON_GetObjectItem(j, "ran")));
		CHECK(std::string(cJSON_GetObjectItem(j, "outcome")->valuestring) == "found");
		CHECK(cJSON_GetObjectItem(j, "exit_code")->valueint == 0);
		CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(j, "devices")) == 1);
		cJSON_Delete(j);
		dxr_probe_result u;
		memset(&u, 0, sizeof(u));
		u.outcome = DXR_PROBE_UNAVAILABLE;
		j = dxr_probe_result_json(&u);
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(j, "ran")));
		CHECK(cJSON_GetObjectItem(j, "exit_code") == nullptr);
		cJSON_Delete(j);
	}
}

TEST_CASE("probe: choosing, checking, fetching and running the asset", "[get][probe][trust]")
{
	Cat cat(v2_with_probe(probe_rule()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	REQUIRE(leia_probe_rule(cat) != nullptr);

	SECTION("Windows x64: the x64 build, the rule's signer and timeout")
	{
		FakeOps f;
		dxr_probe_result r = evaluate(cat, f);
		CHECK(r.outcome == DXR_PROBE_FOUND);
		CHECK(f.fetched_platform == "windows-x64");
		CHECK(f.run_signer == "Leia, Inc.");
		CHECK(f.timeout_ms == 15000);
		CHECK(std::string(r.platform) == "windows-x64");
	}
	SECTION("Windows on ARM64: the arm64 build first")
	{
		FakeOps f;
		evaluate(cat, f, true);
		CHECK(f.fetched_platform == "windows-arm64");
	}
	SECTION("Windows on ARM64 with only an x64 build: that one (it runs emulated)")
	{
		Cat x64only(
		    v2_with_probe(one_asset_rule("windows-x64", R"("file": "p.exe", "size": 10, "sha256": ")" SHA_PROBE
		                                                R"(", "urls": ["https://example.invalid/p.exe"],
		    "signature": { "kind": "authenticode", "signer": "Leia, Inc." })"))
		        .c_str());
		FakeOps f;
		evaluate(x64only, f, true);
		CHECK(f.fetched_platform == "windows-x64");
	}
	SECTION("refused before any download: signer not delegated, wrong kind, bad hash, plain http, revoked, size")
	{
		const std::string ok_head = R"("file": "p.exe", "size": 10, "sha256": ")" SHA_PROBE R"(", )";
		const std::string https = R"("urls": ["https://example.invalid/p.exe"], )";
		const std::string leia_sig = R"("signature": { "kind": "authenticode", "signer": "Leia, Inc." })";
		const std::vector<std::string> bad = {
		    ok_head + https + R"("signature": { "kind": "authenticode", "signer": "Acme Displays, Inc." })",
		    ok_head + https + R"("signature": { "kind": "ed25519", "key_id": "abcdef01" })",
		    ok_head + https.substr(0, 0) + R"("urls": [], )" + leia_sig,
		    ok_head + R"("urls": ["http://example.invalid/p.exe"], )" + leia_sig,
		    R"("file": "p.exe", "size": 10, "sha256": "1234", )" + https + leia_sig,
		    R"("file": "p.exe", "size": 10, "sha256": "ABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABAB", )" +
		        https + leia_sig,
		    R"("file": "p.exe", "size": 10, "sha256": "9999999999999999999999999999999999999999999999999999999999999999", )" +
		        https + leia_sig,
		    R"("file": "../p.exe", "size": 10, "sha256": ")" SHA_PROBE R"(", )" + https + leia_sig,
		    R"("file": "p.exe", "size": 999999999999, "sha256": ")" SHA_PROBE R"(", )" + https + leia_sig,
		};
		for (const std::string &body : bad) {
			Cat c2(v2_with_probe(one_asset_rule("windows-x64", body)).c_str());
			REQUIRE(c2.rc == DXR_GET_OK);
			FakeOps f;
			dxr_probe_result r = evaluate(c2, f);
			CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
			CHECK(std::string(r.reason).find("refused") != std::string::npos);
			CHECK(f.fetches == 0);
		}
	}
	SECTION("the arm64 signer must be delegated under windows-arm64")
	{
		Cat c3(v2_with_probe(probe_rule(), false).c_str());
		FakeOps f;
		dxr_probe_result r = evaluate(c3, f, true);
		CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(std::string(r.reason).find("windows-arm64") != std::string::npos);
		CHECK(f.fetches == 0);
	}
	SECTION("offline, not started, timed out, oversize, busy")
	{
		FakeOps off;
		off.fetch_rc = DXR_GET_DOWNLOAD;
		CHECK(evaluate(cat, off).outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(off.runs == 0);

		FakeOps bad_hash;
		bad_hash.fetch_rc = DXR_GET_VERIFY;
		CHECK(evaluate(cat, bad_hash).outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(bad_hash.runs == 0);

		FakeOps nostart;
		nostart.run_rc = DXR_GET_CHILD;
		CHECK(evaluate(cat, nostart).outcome == DXR_PROBE_UNAVAILABLE);

		FakeOps wrong_signer;
		wrong_signer.run_rc = DXR_GET_VERIFY;
		CHECK(evaluate(cat, wrong_signer).outcome == DXR_PROBE_UNAVAILABLE);

		FakeOps slow;
		slow.timed_out = true;
		CHECK(evaluate(cat, slow).outcome == DXR_PROBE_TIMEOUT);

		FakeOps chatty;
		chatty.output = std::string(DXR_PROBE_MAX_OUTPUT + 10, 'x');
		CHECK(evaluate(cat, chatty).outcome == DXR_PROBE_BAD_OUTPUT);

		FakeOps busy;
		busy.output = R"({"schema":1,"probe":"1.0.0","busy":true,"leia":null,"devices":[]})";
		busy.exit_code = 2;
		CHECK(evaluate(cat, busy).outcome == DXR_PROBE_BUSY);
	}
	SECTION("no build for this platform (a macOS-only rule), and no OS seam")
	{
		Cat mac(
		    v2_with_probe(one_asset_rule("macos-arm64", R"("file": "p.zip", "size": 10, "sha256": ")" SHA_PROBE
		                                                R"(", "urls": ["https://example.invalid/p.zip"],
		    "signature": { "kind": "developer_id" })"))
		        .c_str());
		FakeOps f;
		dxr_probe_result r = evaluate(mac, f);
		CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(std::string(r.reason).find("no probe for") != std::string::npos);
		CHECK(f.fetches == 0);
		dxr_probe_ops none = {};
		dxr_probe_evaluate(&cat.c, dxr_item_find(&cat.c, "leia-sr"), leia_probe_rule(cat), &none, &r);
		CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
	}
}

TEST_CASE("probe: Linux takes its own build, signed inline by a delegated key", "[get][probe][linux][trust]")
{
	LinuxPlatform lp;
	TestKey k(7), acme(8);
	const std::string sig_field = R"(, "sig": "AAAA")";
	const std::string lin = std::string(R"(, "linux-x86_64": { "file": "leiasr-probe-linux-x86_64", "size": 10,
	  "sha256": ")" SHA_PROBE R"(", "urls": ["https://example.invalid/leiasr-probe-linux-x86_64"],
	  "signature": { "kind": "ed25519", "key_id": ")") +
	                        k.id + "\"" + sig_field + " } }";
	auto catalog = [&](const std::string &extra, const std::string &linux_signers) {
		std::string s = v2_with_probe(probe_rule("high", extra));
		const std::string anchor =
		    R"("windows-arm64": [ { "kind": "authenticode", "subject_cn": "Leia, Inc." } ])";
		const size_t at = s.find(anchor);
		REQUIRE(at != std::string::npos);
		s.replace(at, anchor.size(), anchor + R"(, "linux-x86_64": [ )" + linux_signers + " ]");
		return s;
	};
	SECTION("a delegated key and an inline signature: the linux-x86_64 build")
	{
		Cat cat(catalog(lin, k.signer()).c_str());
		REQUIRE(cat.rc == DXR_GET_OK);
		FakeOps f;
		dxr_probe_result r = evaluate(cat, f);
		CHECK(f.fetched_platform == "linux-x86_64");
		CHECK(r.outcome == DXR_PROBE_FOUND);
	}
	SECTION("a key that is not the publisher's: refused before download")
	{
		Cat cat(catalog(lin, acme.signer()).c_str());
		FakeOps f;
		CHECK(evaluate(cat, f).outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(f.fetches == 0);
	}
	SECTION("no inline signature: refused")
	{
		std::string no_sig = lin;
		no_sig.replace(no_sig.find(sig_field), sig_field.size(), "");
		Cat cat(catalog(no_sig, k.signer()).c_str());
		FakeOps f;
		dxr_probe_result r = evaluate(cat, f);
		CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(std::string(r.reason).find("inline signature") != std::string::npos);
		CHECK(f.fetches == 0);
	}
	SECTION("a release with only the Windows builds: nothing to run here")
	{
		Cat cat(catalog("", k.signer()).c_str());
		FakeOps f;
		CHECK(evaluate(cat, f).outcome == DXR_PROBE_UNAVAILABLE);
		CHECK(f.fetches == 0);
	}
}

TEST_CASE("probe: a definitive answer is kept for the run, an indefinite one is retried once", "[get][probe]")
{
	Cat cat(v2_with_probe(probe_rule()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	const cJSON *item = dxr_item_find(&cat.c, "leia-sr");
	const cJSON *rule = leia_probe_rule(cat);
	REQUIRE(rule != nullptr);
	dxr_probe_cache cache;
	memset(&cache, 0, sizeof(cache));
	FakeOps f;
	const dxr_probe_ops o = f.ops();
	dxr_probe_result r;

	SECTION("found: run once, then answered from the cache")
	{
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_FOUND);
		for (int i = 0; i < 5; i++) {
			CHECK_FALSE(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
			CHECK(r.outcome == DXR_PROBE_FOUND);
		}
		CHECK(f.runs == 1);
	}
	SECTION("none is definitive too")
	{
		f.output = R"({"schema":1,"probe":"1.0.0","leia":false,"busy":false,"devices":[]})";
		f.exit_code = 1;
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK_FALSE(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_NONE);
		CHECK(f.runs == 1);
	}
	SECTION("busy is not an answer: asked again, then the last result is kept")
	{
		f.output = R"({"schema":1,"probe":"1.0.0","leia":null,"busy":true,"devices":[]})";
		f.exit_code = 2;
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_BUSY);
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(f.runs == DXR_PROBE_MAX_ATTEMPTS);
		CHECK_FALSE(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_BUSY);
		CHECK(f.runs == DXR_PROBE_MAX_ATTEMPTS);
	}
	SECTION("a timeout, then a found on the retry: the found is kept")
	{
		f.timed_out = true;
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_TIMEOUT);
		f.timed_out = false;
		CHECK(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_FOUND);
		CHECK_FALSE(dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r));
		CHECK(r.outcome == DXR_PROBE_FOUND);
		CHECK(f.runs == 2);
	}
	SECTION("offline: fetched at most twice")
	{
		f.fetch_rc = DXR_GET_OFFLINE;
		for (int i = 0; i < 4; i++) {
			(void)dxr_probe_cached(&cache, &cat.c, item, rule, &o, &r);
			CHECK(r.outcome == DXR_PROBE_UNAVAILABLE);
		}
		CHECK(f.fetches == DXR_PROBE_MAX_ATTEMPTS);
		CHECK(f.runs == 0);
	}
	CHECK(dxr_probe_definitive(DXR_PROBE_FOUND));
	CHECK(dxr_probe_definitive(DXR_PROBE_NONE));
	for (auto o2 : {DXR_PROBE_NOT_RUN, DXR_PROBE_BUSY, DXR_PROBE_FAILED, DXR_PROBE_TIMEOUT, DXR_PROBE_BAD_OUTPUT,
	                DXR_PROBE_UNAVAILABLE}) {
		CHECK_FALSE(dxr_probe_definitive(o2));
	}
}

TEST_CASE("probe: only the deciding verbs and detect run it; list only when asked", "[get][probe]")
{
	for (const char *v : {"plan", "ensure-for", "install", "detect"}) {
		CHECK(dxr_probe_verb_allowed(v, false, false));
		CHECK_FALSE(dxr_probe_verb_allowed(v, false, true)); // --no-probe wins
	}
	for (const char *v : {"list", "outdated"}) {
		CHECK_FALSE(dxr_probe_verb_allowed(v, false, false));
		CHECK(dxr_probe_verb_allowed(v, true, false));
		CHECK_FALSE(dxr_probe_verb_allowed(v, true, true));
	}
	CHECK_FALSE(dxr_probe_verb_allowed(nullptr, true, false));

	// What `list` without --probe answers on a machine only the probe would recognise:
	// not detected, as before the kind existed (no env->probe, so the rule is skipped).
	Cat cat(v2_with_probe(probe_rule()).c_str());
	REQUIRE(cat.rc == DXR_GET_OK);
	ProbeMachine m;
	dxr_env with = m.env_with_probe();
	char why[256] = "";
	REQUIRE(dxr_detect_item(&cat.c, dxr_item_find(&cat.c, "leia-sr"), &with, false, why, sizeof(why)));
	REQUIRE(m.calls == 1);
	dxr_env without = with;
	without.probe = nullptr;
	why[0] = '\0';
	CHECK_FALSE(dxr_detect_item(&cat.c, dxr_item_find(&cat.c, "leia-sr"), &without, false, why, sizeof(why)));
	CHECK(m.calls == 1);
}

/*
 * A licence text as bytes (get_terms_text.h): what every front end shows must be
 * exactly the bytes whose SHA-256 is accepted. FIXTURE texts only.
 */

namespace {

struct Decoded
{
	dxr_terms_encoding enc;
	std::string text, why;
};

Decoded
decode(const std::string &bytes)
{
	char *out = nullptr, why[160];
	size_t n = 0;
	Decoded d;
	d.enc =
	    dxr_terms_decode(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), &out, &n, why, sizeof(why));
	d.text = out != nullptr ? std::string(out, n) : std::string();
	d.why = why;
	if (d.enc == DXR_TERMS_ENC_NONE) {
		CHECK(out == nullptr);
	}
	free(out);
	return d;
}

//! UTF-16 code units, little- or big-endian, after a BOM unless @p bom is false.
std::string
utf16(const std::u16string &s, bool le, bool bom = true)
{
	std::string b;
	if (bom) {
		b += le ? std::string("\xFF\xFE", 2) : std::string("\xFE\xFF", 2);
	}
	for (char16_t c : s) {
		const char lo = static_cast<char>(c & 0xFF), hi = static_cast<char>(c >> 8);
		b += le ? std::string{lo, hi} : std::string{hi, lo};
	}
	return b;
}

} // namespace

TEST_CASE("licence text: only UTF-8, UTF-8 with a BOM, or UTF-16 with a BOM, decoded exactly", "[get][terms]")
{
	SECTION("UTF-8, with and without its BOM")
	{
		Decoded a = decode("FIXTURE TERMS\r\n\tLine 2 \xC3\x9C \xE2\x82\xAC \xF0\x9F\x98\x80\f\n");
		CHECK(a.enc == DXR_TERMS_ENC_UTF8);
		CHECK(a.text == "FIXTURE TERMS\r\n\tLine 2 \xC3\x9C \xE2\x82\xAC \xF0\x9F\x98\x80\f\n");
		Decoded b = decode(
		    "\xEF\xBB\xBF"
		    "FIXTURE TERMS\n");
		CHECK(b.enc == DXR_TERMS_ENC_UTF8_BOM);
		CHECK(b.text == "FIXTURE TERMS\n"); // the BOM is not shown
		CHECK(decode("").enc == DXR_TERMS_ENC_UTF8);
	}
	SECTION("UTF-16 with its BOM: every character, not the first one or two a C string would keep")
	{
		const std::u16string t = u"FIXTURE TERMS \u00DC \u20AC \U0001F600 end\n";
		for (bool le : {true, false}) {
			Decoded d = decode(utf16(t, le));
			CHECK(d.enc == (le ? DXR_TERMS_ENC_UTF16LE : DXR_TERMS_ENC_UTF16BE));
			CHECK(d.text == "FIXTURE TERMS \xC3\x9C \xE2\x82\xAC \xF0\x9F\x98\x80 end\n");
		}
		CHECK(std::string(dxr_terms_encoding_word(DXR_TERMS_ENC_UTF16LE)) == "utf-16le");
		CHECK(dxr_terms_encoding_parse("utf-16be") == DXR_TERMS_ENC_UTF16BE);
		CHECK(dxr_terms_encoding_parse("UTF-8") == DXR_TERMS_ENC_NONE);
		CHECK(dxr_terms_encoding_parse(nullptr) == DXR_TERMS_ENC_NONE);
	}
	SECTION("refused: a text that cannot be shown exactly as it is")
	{
		const std::u16string t = u"FIXTURE TERMS";
		struct Case
		{
			std::string bytes;
			const char *why;
		};
		const std::vector<Case> cases = {
		    {utf16(t, true, false), "NUL"},                                       // UTF-16 without a BOM
		    {std::string("AB\0CD", 5), "NUL"},                                    // a NUL cuts a C string
		    {"FIXTURE \xFF TERMS", "not valid UTF-8"},                            // Latin-1, a legacy code page
		    {"\xC0\xAF", "not valid UTF-8"},                                      // overlong
		    {"\xE0\x80\xAF", "not valid UTF-8"},                                  // overlong
		    {"\xED\xA0\x80", "not valid UTF-8"},                                  // a surrogate in UTF-8
		    {"\xF4\x90\x80\x80", "not valid UTF-8"},                              // above U+10FFFF
		    {"truncated \xE2\x82", "not valid UTF-8"},                            // cut short
		    {"\x80 stray", "not valid UTF-8"},                                    // a stray continuation byte
		    {"FIXTURE \x1B[8mhidden\x1B[0m", "control character"},                // ESC: a terminal acts on it
		    {"bell\x07", "control character"},                                    //
		    {"del\x7F", "control character"},                                     //
		    {"c1 \xC2\x9B", "control character"},                                 // U+009B, CSI
		    {utf16(t, true) + "A", "odd number of bytes"},                        //
		    {utf16(u"x", true) + std::string("\x00\xD8", 2), "unpaired"},         // a high surrogate at the end
		    {utf16(u"x", true) + std::string("\x00\xDC\x61\x00", 4), "unpaired"}, // a low one alone
		    {utf16(u"x", true) + std::string("\x00\xD8\x61\x00", 4), "unpaired"}, // a high one, then no low
		    {utf16(u"x", false) + std::string("\x00\x00", 2), "NUL"},             // a NUL in UTF-16
		};
		for (const Case &c : cases) {
			INFO(c.why);
			Decoded d = decode(c.bytes);
			CHECK(d.enc == DXR_TERMS_ENC_NONE);
			CHECK(d.text.empty());
			CHECK(d.why.find(c.why) != std::string::npos);
		}
	}
}

TEST_CASE("licence text: base64 carries the exact bytes, and only canonical base64 is read", "[get][terms]")
{
	const std::string bytes = std::string("\xFF\xFE\x46\x00\x49\x00\x58\x00\x00\xD8\x00", 11);
	for (size_t n = 0; n <= bytes.size(); n++) {
		const std::string in = bytes.substr(0, n);
		char *b64 = dxr_base64_encode(reinterpret_cast<const uint8_t *>(in.data()), in.size());
		REQUIRE(b64 != nullptr);
		uint8_t *out = nullptr;
		size_t len = 0;
		REQUIRE(dxr_base64_decode(b64, &out, &len));
		CHECK(std::string(reinterpret_cast<char *>(out), len) == in);
		free(out);
		free(b64);
	}
	char *b = dxr_base64_encode(reinterpret_cast<const uint8_t *>("FIXTURE"), 7);
	CHECK(std::string(b) == "RklYVFVSRQ==");
	free(b);
	uint8_t *out = nullptr;
	size_t len = 0;
	for (const char *bad : {"RklYVFVSRQ=", "RklYVFVSRQ", "RklYVFVSRR==", "Rk=YVFVSRQ==", "RklY VFVSRQ==",
	                        "RklYVFVSRQ=A", "RklYVFVS\nRQ==", "=AAA"}) {
		INFO(bad);
		CHECK_FALSE(dxr_base64_decode(bad, &out, &len));
		CHECK(out == nullptr);
	}
	CHECK_FALSE(dxr_base64_decode(nullptr, &out, &len));
}

TEST_CASE("licence acceptance: who accepted is the interactive session's user, never the caller's word", "[get][terms]")
{
	auto user = [](bool known, uint32_t session, const char *name) {
		dxr_session_user u;
		memset(&u, 0, sizeof(u));
		u.known = known;
		u.session = session;
		(void)snprintf(u.user, sizeof(u.user), "%s", name);
		return u;
	};
	char who[300];
	uint32_t s = 99;
	SECTION("an engine started elevated from the user's desktop: its own session's user")
	{
		// Over-the-shoulder UAC: the process runs as the admin, in the standard user's session.
		const dxr_session_user own = user(true, 2, "PC\\alice"), console = user(true, 1, "PC\\bob");
		(void)console;
		CHECK(std::string(dxr_accepter_pick(&own, who, sizeof(who), &s)) == "session");
		CHECK(std::string(who) == "PC\\alice");
		CHECK(s == 2);
	}
	SECTION(
	    "an engine started by a service or deployment tool (SYSTEM, session 0): the flag, never the console's user")
	{
		// carol at the console did nothing: the acceptance came on the command line.
		const dxr_session_user own = user(true, 0, "");
		CHECK(std::string(dxr_accepter_pick(&own, who, sizeof(who), &s)) == "flag");
		CHECK(who[0] == '\0');
		CHECK(s == 0);
	}
	SECTION("no interactive session at all: the flag, and no name is made up")
	{
		const dxr_session_user own = user(true, 0, "NT AUTHORITY\\SYSTEM"), gone = user(true, 0xFFFFFFFFu, "x");
		CHECK(std::string(dxr_accepter_pick(&own, who, sizeof(who), &s)) == "flag");
		CHECK(who[0] == '\0');
		CHECK(s == 0);
		CHECK(std::string(dxr_accepter_pick(&gone, who, sizeof(who), &s)) == "flag");
		const dxr_session_user unread = user(false, 3, "PC\\mallory"), empty = user(true, 1, "");
		CHECK(std::string(dxr_accepter_pick(&unread, who, sizeof(who), &s)) == "flag");
		CHECK(std::string(dxr_accepter_pick(&empty, who, sizeof(who), &s)) == "flag");
		CHECK(std::string(dxr_accepter_pick(nullptr, who, sizeof(who), nullptr)) == "flag");
	}
}

TEST_CASE("licence acceptance: the kept copy of a text is named by its hash", "[get][terms]")
{
	char name[80];
	CHECK(dxr_terms_copy_name("1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E1E", name,
	                          sizeof(name)));
	CHECK(std::string(name) == SHA_TERMS_V1 ".txt");
	CHECK_FALSE(dxr_terms_copy_name("..\\..\\evil", name, sizeof(name)));
	CHECK(name[0] == '\0');
	CHECK_FALSE(dxr_terms_copy_name(SHA_TERMS_V1, name, 68)); // no room for the NUL
	CHECK_FALSE(dxr_terms_copy_name(nullptr, name, sizeof(name)));
}

#ifdef _WIN32
/*
 * The kept copy itself (get_terms_store.c), on the Windows CI runner: written
 * under a temporary root instead of %ProgramData%. Locking the folders to
 * Administrators needs an elevated process (the CI runner is one); elsewhere
 * the test says so and stops.
 */
#include "get_terms_store.h"

#include <windows.h>
#include <aclapi.h>
#include <shlobj.h>

TEST_CASE("licence acceptance: the accepted text is kept, verified, locked to administrators", "[get][terms][win]")
{
	if (!IsUserAnAdmin()) {
		WARN("not elevated: the kept copy cannot be locked to Administrators here; skipped");
		return;
	}
	wchar_t tmp[MAX_PATH], root[MAX_PATH];
	REQUIRE(GetTempPathW(MAX_PATH, tmp) > 0);
	(void)_snwprintf(root, MAX_PATH, L"%lsdxr-terms-test-%lu", tmp, (unsigned long)GetCurrentProcessId());
	REQUIRE(CreateDirectoryW(root, NULL));
	// FIXTURE text: UTF-16LE with its BOM, "FIXTURE LIZENZ Ü v1\n".
	const std::string text = utf16(u"FIXTURE LIZENZ \u00DC v1\n", true);
	const char *sha = "afdc87dc7e883b1203bf6351f6a286da460a7229b563cebcd40eb6c22faf891b";
	wchar_t path[MAX_PATH];
	char why[200] = {0};
	const bool kept = dxr_terms_keep_copy(root, sha, text.data(), text.size(), path, MAX_PATH, why, sizeof(why));
	INFO(why);
	REQUIRE(kept);
	CHECK(wcsstr(path,
	             L"\\DisplayXR\\Catalog\\AcceptedTerms\\"
	             L"afdc87dc7e883b1203bf6351f6a286da460a7229b563cebcd40eb6c22faf891b.txt") != nullptr);
	// The bytes as accepted, whole (a NUL every other byte is not the end of it).
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	REQUIRE(f != INVALID_HANDLE_VALUE);
	char back[256];
	DWORD got = 0;
	CHECK(ReadFile(f, back, sizeof(back), &got, NULL));
	CloseHandle(f);
	CHECK(std::string(back, got) == text);
	// Again: kept as it is. A text that is not of the hash: refused, and nothing replaced.
	CHECK(dxr_terms_keep_copy(root, sha, text.data(), text.size(), path, MAX_PATH, why, sizeof(why)));
	CHECK_FALSE(dxr_terms_keep_copy(root, sha, "FIXTURE OTHER TEXT", 18, path, MAX_PATH, why, sizeof(why)));
	CHECK(std::string(why).find("does not hash") != std::string::npos);
	CHECK_FALSE(dxr_terms_keep_copy(root, "not a hash", "x", 1, path, MAX_PATH, why, sizeof(why)));
	// The folder: a protected DACL (nothing inherited), Users may read and not write.
	wchar_t dir[MAX_PATH];
	(void)_snwprintf(dir, MAX_PATH, L"%ls\\DisplayXR\\Catalog\\AcceptedTerms", root);
	PSECURITY_DESCRIPTOR sd = NULL;
	PACL dacl = NULL;
	REQUIRE(GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &dacl, NULL, &sd) ==
	        ERROR_SUCCESS);
	SECURITY_DESCRIPTOR_CONTROL ctl = 0;
	DWORD rev = 0;
	REQUIRE(GetSecurityDescriptorControl(sd, &ctl, &rev));
	CHECK((ctl & SE_DACL_PROTECTED) != 0);
	bool users_write = false;
	for (DWORD i = 0; dacl != NULL && i < dacl->AceCount; i++) {
		ACCESS_ALLOWED_ACE *ace = NULL;
		if (GetAce(dacl, i, (void **)&ace) && ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
		    IsWellKnownSid((PSID)&ace->SidStart, WinBuiltinUsersSid)) {
			users_write =
			    users_write || (ace->Mask & (FILE_WRITE_DATA | FILE_APPEND_DATA | GENERIC_WRITE)) != 0;
		}
	}
	CHECK_FALSE(users_write);
	LocalFree(sd);
	// A junction on the way is refused.
	wchar_t root2[MAX_PATH];
	(void)_snwprintf(root2, MAX_PATH, L"%ls-link", root);
	(void)CreateDirectoryW(root2, NULL);
	(void)_snwprintf(dir, MAX_PATH, L"%ls\\DisplayXR", root2);
	REQUIRE(CreateDirectoryW(dir, NULL));
	wchar_t catalog_dir[MAX_PATH];
	(void)_snwprintf(catalog_dir, MAX_PATH, L"%ls\\DisplayXR\\Catalog", root2);
	if (CreateSymbolicLinkW(catalog_dir, tmp, SYMBOLIC_LINK_FLAG_DIRECTORY)) {
		CHECK_FALSE(
		    dxr_terms_keep_copy(root2, sha, text.data(), text.size(), path, MAX_PATH, why, sizeof(why)));
		CHECK(std::string(why).find("not a plain folder") != std::string::npos);
		(void)RemoveDirectoryW(catalog_dir);
	}
	// Clean up (the folders are the test's; an elevated process may change their DACL back).
	SHFILEOPSTRUCTW op = {};
	wchar_t both[2 * MAX_PATH + 2] = {0};
	(void)_snwprintf(both, MAX_PATH, L"%ls", root);
	(void)_snwprintf(both + wcslen(both) + 1, MAX_PATH, L"%ls", root2);
	op.wFunc = FO_DELETE;
	op.pFrom = both;
	op.fFlags = FOF_NO_UI;
	(void)SHFileOperationW(&op);
}
#endif

/*
 * A vendor's own installer (`vendor_setup`, get_vendor_setup.h): offered on the
 * item's row, and in no plan, so nothing that installs items ever starts it.
 */
TEST_CASE("vendor setup: listed for a front end, never planned", "[get][vendor]")
{
	const std::string body = R"json({ "schema": 2, "serial": 100, "generated": "2026-11-10T00:00:00Z",
	 "expires": "2026-12-10T00:00:00Z", "channel": "stable",
	 "publishers": { "displayxr": { "name": "DisplayXR", "signers": { "windows-x64": [
	   { "kind": "authenticode", "subject_cn": "Leia, Inc." } ] } } },
	 "items": [ { "id": "ultraleap", "class": "input_provider", "registered_id": "ultraleap", "name": "Hands",
	   "publisher": "displayxr", "version": "0.2.3",
	   "requires": [ { "kind": "external", "name": "Ultraleap tracking software",
	     "detect": [ { "kind": "file_exists", "path": "C:\\UL\\LeapC.dll" } ], "info_url": "https://example.invalid/",
	     "vendor_setup": { "id": "ultraleap-tracking", "after": "Choose Desktop.", "windows-x64": {
	       "version": "6.2.0", "size": 629594088, "sha256": ")json" SHA_HANDS R"json(",
	       "url": "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/6.2.0/tracking-software-windows-6.2.0.exe" } } } ],
	   "assets": { "windows-x64": { "version": "0.2.3", "file": "h.exe", "size": 500000, "sha256": ")json" SHA_ACME
	                         R"json(", "urls": ["https://example.invalid/h.exe"],
	     "signature": { "kind": "authenticode", "signer": "Leia, Inc." }, "installer": { "kind": "exe", "args": ["/S"] },
	     "installed": { "kind": "registry_sz", "path": "HKLM\\Software\\Hands\\Version" } } } } ] })json";
	Cat cat(body.c_str());
	INFO(cat.error);
	REQUIRE(cat.rc == DXR_GET_OK);
	Machine m;
	auto prereq = [&] {
		dxr_env e = m.env();
		cJSON *arr = dxr_list_catalog(&cat.c, &e, false, true);
		const cJSON *r = row(arr, "ultraleap");
		REQUIRE(r != nullptr);
		cJSON *q = cJSON_Duplicate(cJSON_GetArrayItem(cJSON_GetObjectItem(r, "prerequisites"), 0), 1);
		// What the item itself downloads does not count the vendor's file.
		CHECK(cJSON_GetObjectItem(r, "size")->valuedouble == 500000);
		cJSON_Delete(arr);
		return std::shared_ptr<cJSON>(q, cJSON_Delete);
	};

	for (const char *installed : {"", "0.2.3"}) {
		m.sz["HKLM\\Software\\Hands\\Version"] = installed;
		if (installed[0] == '\0') {
			m.sz.clear();
		}
		INFO("item installed: " << installed);
		auto q = prereq();
		const cJSON *v = cJSON_GetObjectItem(q.get(), "vendor_setup");
		REQUIRE(v != nullptr);
		CHECK(std::string(cJSON_GetObjectItem(v, "id")->valuestring) == "ultraleap-tracking");
		CHECK(std::string(cJSON_GetObjectItem(v, "vendor")->valuestring) == "Ultraleap");
		CHECK(cJSON_GetObjectItem(v, "size")->valuedouble == 629594088);
		// What installer/catalog_plan.ps1 decides from: neither says "add it".
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(q.get(), "installable")));
		CHECK(std::string(cJSON_GetObjectItem(q.get(), "action")->valuestring) == "none");
		// And no verb that installs items has a step for it.
		for (auto mode : {DXR_PLAN_INSTALL, DXR_PLAN_ENSURE}) {
			dxr_plan &p = plan(cat, m, "ultraleap", mode);
			for (int i = 0; i < p.n; i++) {
				CHECK(p.steps[i].kind != DXR_STEP_EXTERNAL);
			}
			CHECK(json(p).find("tracking-software-windows") == std::string::npos);
		}
	}

	// Its file alone, left behind by an uninstaller: still missing, and still offered.
	m.files.insert("C:\\UL\\LeapC.dll");
	{
		auto q = prereq();
		CHECK(cJSON_IsFalse(cJSON_GetObjectItem(q.get(), "met")));
		CHECK(cJSON_GetObjectItem(q.get(), "vendor_setup") != nullptr);
	}
	// The services cannot be read: the file decides, as before.
	m.services_readable = false;
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(prereq().get(), "met")));
	m.services_readable = true;
	// The service alone is not enough either.
	m.services.insert("UltraleapTracking");
	m.files.clear();
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(prereq().get(), "met")));
	// Present: nothing to offer.
	m.files.insert("C:\\UL\\LeapC.dll");
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(prereq().get(), "met")));
	CHECK(cJSON_GetObjectItem(prereq().get(), "vendor_setup") == nullptr);

	// `vendor-setup <id>` finds it by that id only.
	dxr_vendor_setup s;
	const cJSON *req = nullptr;
	char why[256];
	CHECK(dxr_find_vendor_setup(&cat.c, "ultraleap-tracking", &s, &req, why, sizeof(why)));
	CHECK(req != nullptr);
	CHECK_FALSE(dxr_find_vendor_setup(&cat.c, "ultraleap", &s, &req, why, sizeof(why)));
	CHECK_FALSE(dxr_find_vendor_setup(&cat.c, "leia-sr", &s, &req, why, sizeof(why)));

	// A catalog that names another address offers nothing, and the rest of the row is as before.
	std::string moved = body;
	moved.replace(moved.find("downloads.ultraleap.com"), 23, "somebody-elses-bucket--");
	Cat bad(moved.c_str());
	REQUIRE(bad.rc == DXR_GET_OK);
	CHECK_FALSE(dxr_find_vendor_setup(&bad.c, "ultraleap-tracking", &s, &req, why, sizeof(why)));
	m.files.clear();
	dxr_env e = m.env();
	cJSON *arr = dxr_list_catalog(&bad.c, &e, false, true);
	const cJSON *q = cJSON_GetArrayItem(cJSON_GetObjectItem(row(arr, "ultraleap"), "prerequisites"), 0);
	CHECK(cJSON_GetObjectItem(q, "vendor_setup") == nullptr);
	CHECK(cJSON_GetObjectItem(q, "info_url") != nullptr);
	cJSON_Delete(arr);
}
