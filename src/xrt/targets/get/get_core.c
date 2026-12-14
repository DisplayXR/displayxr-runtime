// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get core: catalog model, plan and trust decisions (ADR-064
 *         steps 2 and 3). No operating-system calls: see get_core.h.
 */

// Also built into tests/tests_get_catalog, which does not set this on the command line.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "get_core.h"
#include "get_sig.h"
#include "get_signers.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#define RUNTIME_VERSION_PATH "HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Version"
//! Linux: the runtime's own .deb (scripts/package_deb_linux.sh).
#define RUNTIME_VERSION_DPKG DXR_DPKG_SOURCE DXR_RUNTIME_DEB_PACKAGE
#define RUNTIME_ABI_KEY "HKLM\\SOFTWARE\\DisplayXR\\Runtime\\Abi"
//! The runtime version the Abi values were written by. They count only while it is the installed one.
#define RUNTIME_ABI_STAMP RUNTIME_ABI_KEY "\\RuntimeVersion"
#define V1_PUBLISHER "displayxr"

/*
 * Schema 1 only: the Authenticode signers a schema-1 payload may carry. A
 * schema-2 catalog names its publishers' signers itself, in the signed index,
 * and this list plays no part there (ADR-064 §4). The names are shared with
 * `displayxr-cli catalog` (get_signers.h).
 */
static const char *const k_v1_trusted_signers[] = DXR_FIRST_PARTY_SIGNERS;

/*
 * Schema 1 only: what that schema says by component NAME and schema 2 says as
 * data. This table is the single place a component name appears; it is the
 * same mapping scripts/gen_catalog.py uses to derive the schema-2 document.
 */
static const struct
{
	const char *name; //!< schema-1 component
	const char *id;   //!< schema-2 item id
	const char *item_class;
	const char *registered_id;
	const char *label;
	const char *version_path; //!< where today's installers write the installed version
} k_v1_items[] = {
    {"runtime", "runtime", "runtime", NULL, "DisplayXR runtime", RUNTIME_VERSION_PATH},
    {"leia_plugin", "leia-sr", "display_processor", "leia-sr", "Leia display plug-in",
     "HKLM\\SOFTWARE\\DisplayXR\\Plugins\\LeiaSR\\Version"},
    {"browser", "browser", "app", NULL, "DisplayXR Browser", "HKLM\\SOFTWARE\\DisplayXR\\Browser\\Version"},
};

static const struct
{
	const char *item_class;
	const char *root; //!< registration root under HKLM\Software\DisplayXR, NULL when the class has none
	bool loaded;      //!< the runtime or the service maps or spawns it
} k_classes[] = {
    {"runtime", NULL, true},
    {"display_processor", "DisplayProcessors", true},
    {"input_provider", "InputProviders", true},
    {"conversion_provider", "ConversionProviders", true},
    {"tracking_provider", "TrackingProviders", true},
    {"workspace_controller", "WorkspaceControllers", true},
    {"companion", "PoseConsumers", true},
    // §5.6.6 (conversion-provider-discovery.md): a signed tool the CLI runs on the
    // user's request to build a research-only model. Registered under
    // ModelBuilders\<id> (its `Version` value is how an install is recognised);
    // neither the runtime nor the service loads it.
    {"model_builder", "ModelBuilders", false},
    {"app", NULL, false},
    {"sdk", NULL, false},
};

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/*
 * Platform.
 */

static const char *g_platform = DXR_PLATFORM;
static bool g_allow_file_urls = false;

const char *
dxr_platform(void)
{
	return g_platform;
}

void
dxr_set_platform(const char *platform)
{
	g_platform = platform != NULL ? platform : DXR_PLATFORM;
}

bool
dxr_platform_is_windows(void)
{
	return strcmp(g_platform, DXR_PLATFORM_WINDOWS) == 0;
}

void
dxr_core_allow_file_urls(bool allow)
{
	g_allow_file_urls = allow;
}

//! Where the installed runtime's version is read when the catalog does not say.
static const char *
runtime_version_source(void)
{
	return dxr_platform_is_windows() ? RUNTIME_VERSION_PATH : RUNTIME_VERSION_DPKG;
}

//! "no signed Windows build in the catalog", for this platform.
static const char *
no_build_text(void)
{
	return dxr_platform_is_windows() ? "no signed Windows build in the catalog"
	                                 : "no signed build for this platform in the catalog";
}

/*
 * Helpers.
 */

int
dxr_vercmp(const char *a, const char *b)
{
	for (int i = 0; i < 4; i++) {
		unsigned long x = 0, y = 0;
		if (a && *a >= '0' && *a <= '9') {
			x = strtoul(a, (char **)&a, 10);
		}
		if (b && *b >= '0' && *b <= '9') {
			y = strtoul(b, (char **)&b, 10);
		}
		if (x != y) {
			return x < y ? -1 : 1;
		}
		if (a && *a == '.') {
			a++;
		}
		if (b && *b == '.') {
			b++;
		}
	}
	return 0;
}

const char *
dxr_floor_of(const char *req)
{
	if (req == NULL) {
		return NULL;
	}
	if (strncmp(req, ">=", 2) == 0) {
		req += 2;
	}
	while (*req == ' ') {
		req++;
	}
	return *req ? req : NULL;
}

time_t
dxr_parse_utc(const char *s)
{
	int y, mo, d, h, mi, se;
	if (s == NULL || sscanf(s, "%d-%d-%dT%d:%d:%dZ", &y, &mo, &d, &h, &mi, &se) != 6 || y < 1970 || mo < 1 ||
	    mo > 12 || d < 1 || d > 31) {
		return 0;
	}
	// Days from the civil date (no timegm / _mkgmtime: neither is portable).
	long long yy = mo <= 2 ? y - 1 : y;
	long long era = yy / 400;
	long long yoe = yy - era * 400;
	long long doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	long long days = era * 146097 + doe - 719468;
	return (time_t)(days * 86400 + h * 3600 + mi * 60 + se);
}

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static const cJSON *
jobj(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsObject(v) ? v : NULL;
}

static const cJSON *
jarr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsArray(v) ? v : NULL;
}

static void
copy(char *out, size_t n, const char *s)
{
	(void)snprintf(out, n, "%s", s ? s : "");
}

static const char *
class_root(const char *item_class)
{
	for (size_t i = 0; item_class && i < ARRAY_SIZE(k_classes); i++) {
		if (strcmp(k_classes[i].item_class, item_class) == 0) {
			return k_classes[i].root;
		}
	}
	return NULL;
}

static bool
class_known(const char *item_class)
{
	for (size_t i = 0; item_class && i < ARRAY_SIZE(k_classes); i++) {
		if (strcmp(k_classes[i].item_class, item_class) == 0) {
			return true;
		}
	}
	return false;
}

bool
dxr_class_is_loaded(const char *item_class)
{
	for (size_t i = 0; item_class && i < ARRAY_SIZE(k_classes); i++) {
		if (strcmp(k_classes[i].item_class, item_class) == 0) {
			return k_classes[i].loaded;
		}
	}
	return true; // unknown: assume the careful answer
}

/*
 * Catalog.
 */

//! Schema-1 `windows` block -> schema-2 asset. Same bytes, same signer, regrouped.
static cJSON *
v1_asset(const cJSON *win, const char *default_version_path)
{
	cJSON *a = cJSON_CreateObject();
	static const char *const same[] = {"version", "file", "size", "sha256", "urls"};
	for (size_t i = 0; i < ARRAY_SIZE(same); i++) {
		const cJSON *v = cJSON_GetObjectItemCaseSensitive(win, same[i]);
		if (v) {
			cJSON_AddItemToObject(a, same[i], cJSON_Duplicate(v, 1));
		}
	}
	if (jstr(win, "signer")) {
		cJSON *sig = cJSON_AddObjectToObject(a, "signature");
		cJSON_AddStringToObject(sig, "kind", "authenticode");
		cJSON_AddStringToObject(sig, "signer", jstr(win, "signer"));
	}
	cJSON *ins = cJSON_AddObjectToObject(a, "installer");
	cJSON_AddStringToObject(ins, "kind", "exe");
	const cJSON *args = cJSON_GetObjectItemCaseSensitive(win, "args");
	cJSON_AddItemToObject(ins, "args", args ? cJSON_Duplicate(args, 1) : cJSON_CreateArray());
	cJSON_AddStringToObject(ins, "scope", "machine");
	cJSON_AddStringToObject(ins, "elevation", "required");
	const char *reg = jstr(win, "registry_version");
	cJSON *inst = cJSON_AddObjectToObject(a, "installed");
	cJSON_AddStringToObject(inst, "kind", "registry_sz");
	cJSON_AddStringToObject(inst, "path", reg ? reg : default_version_path);
	return a;
}

static cJSON *
v1_to_model(const cJSON *v1)
{
	cJSON *m = cJSON_CreateObject();
	cJSON_AddNumberToObject(m, "schema", 2);
	cJSON *pubs = cJSON_AddObjectToObject(m, "publishers");
	cJSON *pub = cJSON_AddObjectToObject(pubs, V1_PUBLISHER);
	cJSON_AddStringToObject(pub, "name", "DisplayXR");
	// Schema 1 describes Windows installers only, whatever platform reads it.
	cJSON *signers = cJSON_AddArrayToObject(cJSON_AddObjectToObject(pub, "signers"), DXR_PLATFORM_WINDOWS);
	for (size_t i = 0; i < ARRAY_SIZE(k_v1_trusted_signers); i++) {
		cJSON *s = cJSON_CreateObject();
		cJSON_AddStringToObject(s, "kind", "authenticode");
		cJSON_AddStringToObject(s, "subject_cn", k_v1_trusted_signers[i]);
		cJSON_AddItemToArray(signers, s);
	}
	cJSON *items = cJSON_AddArrayToObject(m, "items");
	const cJSON *comps = jobj(v1, "components");
	for (size_t i = 0; i < ARRAY_SIZE(k_v1_items); i++) {
		const cJSON *comp = jobj(comps, k_v1_items[i].name);
		if (comp == NULL) {
			continue;
		}
		cJSON *it = cJSON_CreateObject();
		cJSON_AddStringToObject(it, "id", k_v1_items[i].id);
		if (strcmp(k_v1_items[i].id, k_v1_items[i].name) != 0) {
			cJSON *al = cJSON_AddArrayToObject(it, "aliases");
			cJSON_AddItemToArray(al, cJSON_CreateString(k_v1_items[i].name));
		}
		cJSON_AddStringToObject(it, "class", k_v1_items[i].item_class);
		if (k_v1_items[i].registered_id) {
			cJSON_AddStringToObject(it, "registered_id", k_v1_items[i].registered_id);
		}
		cJSON_AddStringToObject(it, "name", k_v1_items[i].label);
		cJSON_AddStringToObject(it, "publisher", V1_PUBLISHER);
		if (jstr(comp, "recommended")) {
			cJSON_AddStringToObject(it, "version", jstr(comp, "recommended"));
		}
		const char *floor = jstr(jobj(comp, "requires"), "runtime");
		if (floor) {
			cJSON *r = cJSON_CreateObject();
			cJSON_AddStringToObject(r, "kind", "runtime");
			cJSON_AddStringToObject(r, "version", floor);
			cJSON_AddItemToArray(cJSON_AddArrayToObject(it, "requires"), r);
		}
		const cJSON *win = jobj(comp, "windows");
		if (win) {
			cJSON_AddItemToObject(cJSON_AddObjectToObject(it, "assets"), DXR_PLATFORM_WINDOWS,
			                      v1_asset(win, k_v1_items[i].version_path));
		}
		// Today's installers write the version here whether or not the catalog
		// has a fetchable build of the component.
		cJSON_AddStringToObject(it, "x-installed-path", k_v1_items[i].version_path);
		const cJSON *detect = jarr(comp, "detect");
		if (detect) {
			cJSON_AddItemToObject(it, "detect", cJSON_Duplicate(detect, 1));
		}
		cJSON_AddItemToArray(items, it);
	}
	return m;
}

int
dxr_catalog_parse(const char *body, size_t len, time_t now, struct dxr_catalog *c, char *err, size_t err_size)
{
	memset(c, 0, sizeof(*c));
	c->doc = cJSON_ParseWithLength(body, len);
	const cJSON *schema = c->doc ? cJSON_GetObjectItemCaseSensitive(c->doc, "schema") : NULL;
	if (!cJSON_IsNumber(schema) || (schema->valueint != 1 && schema->valueint != 2)) {
		copy(err, err_size, c->doc ? "unsupported schema" : "not JSON");
		dxr_catalog_free(c);
		return DXR_GET_OFFLINE;
	}
	c->schema = schema->valueint;
	const cJSON *serial = cJSON_GetObjectItemCaseSensitive(c->doc, "serial");
	c->serial = cJSON_IsNumber(serial) ? (long long)serial->valuedouble : 0;

	time_t exp = dxr_parse_utc(jstr(c->doc, "expires"));
	if (exp == 0 || now > exp) {
		(void)snprintf(err, err_size, "expired (%s)", jstr(c->doc, "expires") ? jstr(c->doc, "expires") : "?");
		dxr_catalog_free(c);
		return DXR_GET_OFFLINE;
	}
	c->model = c->schema == 1 ? v1_to_model(c->doc) : c->doc;
	c->items = jarr(c->model, "items");
	c->publishers = jobj(c->model, "publishers");
	c->revoked = jarr(c->model, "revoked");
	if (c->items == NULL || c->publishers == NULL) {
		copy(err, err_size, "no items or no publishers");
		dxr_catalog_free(c);
		return DXR_GET_OFFLINE;
	}
	return DXR_GET_OK;
}

void
dxr_catalog_free(struct dxr_catalog *c)
{
	if (c->model != NULL && c->model != c->doc) {
		cJSON_Delete(c->model);
	}
	cJSON_Delete(c->doc);
	memset(c, 0, sizeof(*c));
}

const char *
dxr_item_id(const cJSON *item)
{
	return jstr(item, "id");
}

const char *
dxr_item_class(const cJSON *item)
{
	return jstr(item, "class");
}

bool
dxr_item_research(const cJSON *item)
{
	return cJSON_IsTrue(item != NULL ? cJSON_GetObjectItemCaseSensitive(item, "research") : NULL);
}

const char *
dxr_item_legacy_name(const cJSON *item)
{
	const cJSON *al = jarr(item, "aliases");
	const cJSON *first = al ? cJSON_GetArrayItem(al, 0) : NULL;
	return cJSON_IsString(first) ? first->valuestring : dxr_item_id(item);
}

const char *
dxr_item_label(const cJSON *item)
{
	const char *n = jstr(item, "name");
	return n ? n : dxr_item_id(item);
}

const cJSON *
dxr_item_find(const struct dxr_catalog *c, const char *name)
{
	const cJSON *it;
	if (name == NULL) {
		return NULL;
	}
	cJSON_ArrayForEach(it, c->items)
	{
		const char *id = dxr_item_id(it);
		if (id == NULL || !class_known(dxr_item_class(it))) {
			continue; // a class this build does not know is skipped, not guessed at
		}
		if (strcmp(id, name) == 0) {
			return it;
		}
		const cJSON *al;
		cJSON_ArrayForEach(al, jarr(it, "aliases"))
		{
			if (cJSON_IsString(al) && strcmp(al->valuestring, name) == 0) {
				return it;
			}
		}
	}
	return NULL;
}

const cJSON *
dxr_runtime_item(const struct dxr_catalog *c)
{
	const cJSON *it;
	cJSON_ArrayForEach(it, c->items)
	{
		const char *cls = dxr_item_class(it);
		if (cls != NULL && strcmp(cls, "runtime") == 0 && dxr_item_id(it) != NULL) {
			return it;
		}
	}
	return NULL;
}

static const cJSON *
platform_asset(const cJSON *item)
{
	return jobj(jobj(item, "assets"), dxr_platform());
}

const cJSON *
dxr_item_asset(const cJSON *item)
{
	const cJSON *a = platform_asset(item);
	return (a != NULL && jobj(a, "listing") == NULL) ? a : NULL;
}

bool
dxr_installed_path(const cJSON *item, char *out, size_t out_size)
{
	out[0] = '\0';
	const cJSON *inst = jobj(dxr_item_asset(item), "installed");
	const char *kind = jstr(inst, "kind");
	const char *cls = dxr_item_class(item);
	if (kind != NULL && strcmp(kind, "registry_sz") == 0 && jstr(inst, "path") != NULL) {
		copy(out, out_size, jstr(inst, "path"));
	} else if (kind != NULL && strcmp(kind, "dpkg") == 0 && dxr_deb_package_ok(jstr(inst, "package"))) {
		(void)snprintf(out, out_size, DXR_DPKG_SOURCE "%s", jstr(inst, "package"));
	} else if (jstr(item, "x-installed-path") != NULL) {
		copy(out, out_size, jstr(item, "x-installed-path"));
	} else if (cls != NULL && strcmp(cls, "runtime") == 0) {
		copy(out, out_size, runtime_version_source());
	} else if (dxr_platform_is_windows() && class_root(cls) != NULL && jstr(item, "registered_id") != NULL) {
		// `registration_row`, and the fallback when the item has no asset here:
		// the Version value of the item's own class row.
		(void)snprintf(out, out_size, "HKLM\\Software\\DisplayXR\\%s\\%s\\Version", class_root(cls),
		               jstr(item, "registered_id"));
	}
	return out[0] != '\0';
}

//! The installed runtime's version when the catalog has no runtime item to say where it is.
static bool
runtime_installed(const struct dxr_env *env, char *out, size_t out_size)
{
	out[0] = '\0';
	if (env->assume_runtime != NULL) {
		copy(out, out_size, env->assume_runtime);
		return out[0] != '\0';
	}
	return dxr_version_read(env, runtime_version_source(), out, out_size);
}

bool
dxr_version_read(const struct dxr_env *env, const char *source, char *out, size_t out_size)
{
	out[0] = '\0';
	if (source == NULL || source[0] == '\0') {
		return false;
	}
	const size_t pl = strlen(DXR_DPKG_SOURCE);
	if (strncmp(source, DXR_DPKG_SOURCE, pl) == 0) {
		return dxr_deb_package_ok(source + pl) && env->pkg_version != NULL &&
		       env->pkg_version(env->user, source + pl, out, out_size) && out[0] != '\0';
	}
	return env->reg_sz != NULL && env->reg_sz(env->user, source, out, out_size) && out[0] != '\0';
}

bool
dxr_deb_package_ok(const char *name)
{
	if (name == NULL || strlen(name) < 2 || strlen(name) > 100) {
		return false;
	}
	for (const char *p = name; *p != '\0'; p++) {
		const char ch = *p;
		const bool alnum = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
		if (!alnum && (p == name || (ch != '+' && ch != '.' && ch != '-'))) {
			return false;
		}
	}
	return true;
}

//! One "Field: value" line of a dpkg stanza: true when @p line (of @p n bytes) is @p field, value in @p out.
static bool
dpkg_field(const char *line, size_t n, const char *field, char *out, size_t out_size)
{
	const size_t fl = strlen(field);
	if (n <= fl || strncmp(line, field, fl) != 0 || line[fl] != ':') {
		return false;
	}
	size_t i = fl + 1;
	while (i < n && (line[i] == ' ' || line[i] == '\t')) {
		i++;
	}
	size_t e = n;
	while (e > i && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r')) {
		e--;
	}
	(void)snprintf(out, out_size, "%.*s", (int)(e - i), line + i);
	return true;
}

bool
dxr_dpkg_status_version(const char *status, size_t len, const char *package, char *out, size_t out_size)
{
	out[0] = '\0';
	if (status == NULL || package == NULL) {
		return false;
	}
	char pkg[128] = {0}, st[128] = {0}, ver[128] = {0}, v[128];
	const char *p = status, *end = status + len;
	for (;;) {
		const char *nl = p < end ? memchr(p, '\n', (size_t)(end - p)) : NULL;
		const char *le = nl != NULL ? nl : end;
		const size_t n = (size_t)(le - p);
		// A blank line (or the end) closes a stanza.
		if (n == 0 || (n == 1 && p[0] == '\r')) {
			// `<want> ok installed`: installed whatever the selection says
			// (install, hold, deinstall: still on the machine until removed).
			const size_t sl = strlen(st), tl = strlen(" ok installed");
			const bool installed = sl > tl && strcmp(st + sl - tl, " ok installed") == 0;
			if (strcmp(pkg, package) == 0 && installed && ver[0] != '\0') {
				const char *colon = strchr(ver, ':');
				const char *bare = colon != NULL ? colon + 1 : ver; // the epoch is not part of A.B.C
				copy(out, out_size, bare);
				return out[0] != '\0';
			}
			pkg[0] = st[0] = ver[0] = '\0';
		} else if (p[0] != ' ' && p[0] != '\t') { // continuation lines belong to multi-line fields
			if (dpkg_field(p, n, "Package", v, sizeof(v))) {
				copy(pkg, sizeof(pkg), v);
			} else if (dpkg_field(p, n, "Status", v, sizeof(v))) {
				copy(st, sizeof(st), v);
			} else if (dpkg_field(p, n, "Version", v, sizeof(v))) {
				copy(ver, sizeof(ver), v);
			}
		}
		if (le >= end) {
			if (n == 0) {
				break;
			}
			p = end; // one more pass with n == 0 closes the last stanza
			continue;
		}
		p = le + 1;
	}
	return false;
}

bool
dxr_installed_version(const struct dxr_env *env, const cJSON *item, char *out, size_t out_size)
{
	char path[512];
	out[0] = '\0';
	const char *cls = dxr_item_class(item);
	if (env->assume_runtime != NULL && cls != NULL && strcmp(cls, "runtime") == 0) {
		copy(out, out_size, env->assume_runtime);
		return out[0] != '\0';
	}
	if (dxr_installed_path(item, path, sizeof(path))) {
		return dxr_version_read(env, path, out, out_size);
	}
	// No rule to read: the receipt is all there is to go on.
	struct dxr_receipt r;
	if (env->receipt != NULL && dxr_item_id(item) != NULL && env->receipt(env->user, dxr_item_id(item), &r) &&
	    r.version[0] != '\0') {
		copy(out, out_size, r.version);
		return true;
	}
	return false;
}

static bool
safe_file_name(const char *f)
{
	return f != NULL && f[0] != '\0' && strpbrk(f, "/\\:") == NULL && strcmp(f, "..") != 0 && strcmp(f, ".") != 0;
}

int
dxr_deb_asset_rules(const cJSON *item, const cJSON *asset, const char *file_package, char *reason, size_t reason_size)
{
	reason[0] = '\0';
	const char *file = jstr(asset, "file");
	const size_t fl = file != NULL ? strlen(file) : 0;
	if (fl <= 4 || strcmp(file + fl - 4, ".deb") != 0) {
		(void)snprintf(reason, reason_size, "a deb asset's file must end in .deb (\"%s\")", file ? file : "");
		return DXR_GET_VERIFY;
	}
	const cJSON *inst = jobj(asset, "installed");
	const char *ik = jstr(inst, "kind"), *pkg = jstr(inst, "package");
	if (ik == NULL || strcmp(ik, "dpkg") != 0 || !dxr_deb_package_ok(pkg)) {
		copy(reason, reason_size, "a deb asset needs installed: {kind: dpkg, package: <Debian package name>}");
		return DXR_GET_VERIFY;
	}
	const cJSON *un = jobj(asset, "uninstall");
	if (un != NULL) {
		const char *uk = jstr(un, "kind"), *un_name = jstr(un, "name");
		if (uk == NULL || strcmp(uk, "package") != 0 || un_name == NULL || strcmp(un_name, pkg) != 0) {
			(void)snprintf(reason, reason_size,
			               "its uninstall rule does not remove the package it installs (\"%s\")", pkg);
			return DXR_GET_VERIFY;
		}
	}
	// The runtime is never installed or replaced through an item that is not
	// the runtime: a package name must not get around that rule.
	const char *cls = dxr_item_class(item);
	if (strcmp(pkg, DXR_RUNTIME_DEB_PACKAGE) == 0 && (cls == NULL || strcmp(cls, "runtime") != 0)) {
		(void)snprintf(reason, reason_size, "item \"%s\" (class %s) names the runtime's own package %s",
		               dxr_item_id(item) ? dxr_item_id(item) : "?", cls ? cls : "?", pkg);
		return DXR_GET_VERIFY;
	}
	if (file_package != NULL && strcmp(file_package, pkg) != 0) {
		(void)snprintf(reason, reason_size, "the downloaded package is \"%s\", not the catalog's \"%s\"",
		               file_package, pkg);
		return DXR_GET_VERIFY;
	}
	return DXR_GET_OK;
}

//! Exactly 8 lowercase hex digits.
static bool
key_id_ok(const char *k)
{
	if (k == NULL || strlen(k) != 8) {
		return false;
	}
	for (int i = 0; i < 8; i++) {
		if (!((k[i] >= '0' && k[i] <= '9') || (k[i] >= 'a' && k[i] <= 'f'))) {
			return false;
		}
	}
	return true;
}

int
dxr_asset_ed25519_key(const struct dxr_catalog *c,
                      const cJSON *item,
                      const cJSON *asset,
                      uint8_t pub[32],
                      char key_id[9],
                      char *reason,
                      size_t reason_size)
{
	reason[0] = '\0';
	key_id[0] = '\0';
	const cJSON *sig = jobj(asset, "signature");
	const char *skind = jstr(sig, "kind"), *want = jstr(sig, "key_id");
	if (sig == NULL) {
		copy(reason, reason_size, "the asset is not signed; only signed assets are installed");
		return DXR_GET_VERIFY;
	}
	if (skind == NULL || strcmp(skind, "ed25519") != 0) {
		(void)snprintf(reason, reason_size, "unknown signature kind \"%s\" for %s", skind ? skind : "(none)",
		               dxr_platform());
		return DXR_GET_VERIFY;
	}
	if (!key_id_ok(want)) {
		copy(reason, reason_size, "the asset's signature names no valid key_id (8 lowercase hex digits)");
		return DXR_GET_VERIFY;
	}
	// The key must be one the signed index delegates to THIS item's publisher,
	// for this platform: another publisher's key cannot vouch for it.
	const char *pub_id = jstr(item, "publisher");
	const cJSON *delegated = jarr(jobj(jobj(c->publishers, pub_id ? pub_id : ""), "signers"), dxr_platform());
	const cJSON *d;
	cJSON_ArrayForEach(d, delegated)
	{
		const char *dk = jstr(d, "kind"), *dkid = jstr(d, "key_id"), *b64 = jstr(d, "public_key");
		if (dk == NULL || strcmp(dk, "ed25519") != 0 || dkid == NULL || strcmp(dkid, want) != 0) {
			continue;
		}
		uint8_t raw[33];
		char got[9];
		if (b64 == NULL || dxr_b64_decode(b64, raw, (int)sizeof(raw)) != 32) {
			(void)snprintf(reason, reason_size, "publisher \"%s\" lists key %s with no valid public_key",
			               pub_id ? pub_id : "(none)", want);
			return DXR_GET_VERIFY;
		}
		// Recomputed, never taken from the field.
		dxr_ed25519_key_id(raw, got);
		if (strcmp(got, want) != 0) {
			(void)snprintf(reason, reason_size,
			               "publisher \"%s\" lists key_id %s for a public key whose id is %s",
			               pub_id ? pub_id : "(none)", want, got);
			return DXR_GET_VERIFY;
		}
		memcpy(pub, raw, 32);
		copy(key_id, 9, got);
		return DXR_GET_OK;
	}
	(void)snprintf(reason, reason_size, "catalog names signing key %s, which is not delegated to publisher \"%s\"",
	               want, pub_id ? pub_id : "(none)");
	return DXR_GET_VERIFY;
}

int
dxr_asset_check(const struct dxr_catalog *c,
                const cJSON *item,
                const cJSON *asset,
                const char *actual_cn,
                char *reason,
                size_t reason_size)
{
	reason[0] = '\0';
	if (asset == NULL || jobj(asset, "listing") != NULL) {
		copy(reason, reason_size, no_build_text());
		return DXR_GET_NOT_FETCHABLE;
	}
	const char *sha = jstr(asset, "sha256");
	const cJSON *size = cJSON_GetObjectItemCaseSensitive(asset, "size");
	const cJSON *urls = jarr(asset, "urls");
	bool urls_ok = urls != NULL && cJSON_GetArraySize(urls) > 0;
	const cJSON *u;
	cJSON_ArrayForEach(u, urls)
	{
		urls_ok = urls_ok && cJSON_IsString(u) &&
		          (strncmp(u->valuestring, "https://", 8) == 0 ||
		           (g_allow_file_urls && strncmp(u->valuestring, "file:///", 8) == 0));
	}
	if (sha == NULL || strlen(sha) != 64 || !safe_file_name(jstr(asset, "file")) || !cJSON_IsNumber(size) ||
	    size->valuedouble <= 0 || !urls_ok) {
		copy(reason, reason_size, "malformed catalog entry");
		return DXR_GET_NOT_FETCHABLE;
	}
	const cJSON *rv;
	cJSON_ArrayForEach(rv, c->revoked)
	{
		const char *rsha = jstr(rv, "sha256");
		if (rsha != NULL && strcmp(rsha, sha) == 0) {
			(void)snprintf(reason, reason_size, "this build was revoked%s%s",
			               jstr(rv, "reason") ? ": " : "", jstr(rv, "reason") ? jstr(rv, "reason") : "");
			return DXR_GET_VERIFY;
		}
	}
	const char *ikind = jstr(jobj(asset, "installer"), "kind");
	// The one installer kind each engine runs: Windows `exe`, Linux `deb`.
	const char *want_kind = dxr_platform_is_windows() ? "exe" : "deb";
	if (ikind == NULL || strcmp(ikind, want_kind) != 0) {
		(void)snprintf(reason, reason_size, "installer kind \"%s\" is not supported by this dxr-get",
		               ikind ? ikind : "(none)");
		return DXR_GET_NOT_FETCHABLE;
	}
	// Every installable binary is signed: there is no hash-pinned-only form,
	// and dxr-get never writes a Trust\Allowlist row to stand in for one.
	const cJSON *sig = jobj(asset, "signature");
	if (sig == NULL) {
		copy(reason, reason_size, "the asset is not signed; only signed assets are installed");
		return DXR_GET_NOT_FETCHABLE;
	}
	if (!dxr_platform_is_windows()) {
		const int pr = dxr_deb_asset_rules(item, asset, NULL, reason, reason_size);
		if (pr != DXR_GET_OK) {
			return pr;
		}
		// A detached Ed25519 signature, by a key delegated to this item's publisher.
		uint8_t pub[32];
		char kid[9];
		return dxr_asset_ed25519_key(c, item, asset, pub, kid, reason, reason_size);
	}
	const char *skind = jstr(sig, "kind"), *signer = jstr(sig, "signer");
	if (skind == NULL || strcmp(skind, "authenticode") != 0 || signer == NULL || signer[0] == '\0') {
		(void)snprintf(reason, reason_size, "unknown signature kind \"%s\"", skind ? skind : "(none)");
		return DXR_GET_VERIFY;
	}
	// The signer must be one the signed index delegates to THIS item's
	// publisher: another publisher's signer cannot vouch for it.
	const char *pub_id = jstr(item, "publisher");
	const cJSON *delegated = jarr(jobj(jobj(c->publishers, pub_id ? pub_id : ""), "signers"), dxr_platform());
	bool found = false;
	const cJSON *d;
	cJSON_ArrayForEach(d, delegated)
	{
		const char *dk = jstr(d, "kind"), *cn = jstr(d, "subject_cn");
		found =
		    found || (dk != NULL && strcmp(dk, "authenticode") == 0 && cn != NULL && strcmp(cn, signer) == 0);
	}
	if (!found) {
		(void)snprintf(reason, reason_size,
		               "catalog names signer \"%s\", which is not delegated to publisher \"%s\"", signer,
		               pub_id ? pub_id : "(none)");
		return DXR_GET_VERIFY;
	}
	if (actual_cn != NULL && strcmp(actual_cn, signer) != 0) {
		(void)snprintf(reason, reason_size, "Authenticode signer \"%s\" does not match \"%s\"", actual_cn,
		               signer);
		return DXR_GET_VERIFY;
	}
	return DXR_GET_OK;
}

/*
 * Detection.
 */

static bool
absolute_windows_path(const char *p)
{
	return p != NULL && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' &&
	       (p[2] == '\\' || p[2] == '/') && strchr(p, '%') == NULL;
}

//! An absolute POSIX path with nothing to expand and no `..` component.
static bool
absolute_posix_path(const char *p)
{
	return p != NULL && p[0] == '/' && strchr(p, '%') == NULL && strchr(p, '$') == NULL &&
	       strstr(p, "/../") == NULL && (strlen(p) < 3 || strcmp(p + strlen(p) - 3, "/..") != 0);
}

/*!
 * A `file_exists` path this engine looks at: the rule carries no platform, so
 * each engine takes the path shape of its own platform and finds no file for
 * the other (a Windows engine never resolves `/opt/...` against its drive).
 */
static bool
absolute_path_here(const char *p)
{
	return dxr_platform_is_windows() ? absolute_windows_path(p) : absolute_posix_path(p);
}

static bool
u16_of(const cJSON *o, const char *k, uint16_t *out)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	// An integer in 0..65535: 16711.9 is malformed, not 16711 (#2742).
	if (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 65535 ||
	    (double)(uint16_t)v->valuedouble != v->valuedouble) {
		return false;
	}
	*out = (uint16_t)v->valueint;
	return true;
}

/*!
 * The id part of an `edid` (prod) or `usb` (pid) rule: an exact `<k>`, else an
 * inclusive `<k>_min`..`<k>_max`, else (neither) any id, with @p specific false.
 * Returns false for a malformed rule.
 */
static bool
id_range(const cJSON *r, const char *k, uint16_t *lo, uint16_t *hi, bool *specific)
{
	char kmin[16], kmax[16];
	(void)snprintf(kmin, sizeof(kmin), "%s_min", k);
	(void)snprintf(kmax, sizeof(kmax), "%s_max", k);
	const bool has_exact = cJSON_GetObjectItemCaseSensitive(r, k) != NULL;
	const bool has_min = cJSON_GetObjectItemCaseSensitive(r, kmin) != NULL;
	const bool has_max = cJSON_GetObjectItemCaseSensitive(r, kmax) != NULL;
	*specific = true;
	if (has_exact) {
		if (has_min || has_max || !u16_of(r, k, lo)) {
			return false;
		}
		*hi = *lo;
		return true;
	}
	if (has_min || has_max) {
		return has_min && has_max && u16_of(r, kmin, lo) && u16_of(r, kmax, hi) && *lo <= *hi;
	}
	*specific = false;
	*lo = 0;
	*hi = 0xFFFF;
	return true;
}

bool
dxr_detect_rules(const cJSON *rules, const struct dxr_env *env, bool high_only, char *why, size_t why_size)
{
	why[0] = '\0';
	if (!cJSON_IsArray(rules)) {
		return false;
	}
	struct dxr_edid_id ids[DXR_MAX_EDIDS];
	struct dxr_usb_id usb[DXR_MAX_USB];
	int n = -1, n_usb = -1; // gathered on first use: most rule sets have no EDID / USB rule
	const cJSON *r;
	cJSON_ArrayForEach(r, rules)
	{
		const char *kind = jstr(r, "kind");
		const char *conf = jstr(r, "confidence");
		const char *note = jstr(r, "note");
		const char *key = jstr(r, "key"), *val = jstr(r, "value");
		bool high = conf != NULL && strcmp(conf, "high") == 0;
		if (kind == NULL) {
			continue;
		}
		if (strcmp(kind, "edid") == 0 || strcmp(kind, "usb") == 0) {
			// #2737: `edid` {man, prod | prod_min..prod_max} and `usb`
			// {vid, pid | pid_min..pid_max}. A rule with no product id matches
			// any product of that vendor (Dell and Acer ship 2D monitors too):
			// never high confidence, whatever it claims. Malformed: no match.
			const bool edid = kind[0] == 'e';
			uint16_t want = 0, lo = 0, hi = 0;
			bool specific = false;
			if (!u16_of(r, edid ? "man" : "vid", &want) ||
			    !id_range(r, edid ? "prod" : "pid", &lo, &hi, &specific)) {
				continue;
			}
			high = high && specific;
			if (high_only && !high) {
				continue;
			}
			if (edid && n < 0) {
				n = env->edids != NULL ? env->edids(env->user, ids, DXR_MAX_EDIDS) : 0;
			}
			if (!edid && n_usb < 0) {
				n_usb = env->usb != NULL ? env->usb(env->user, usb, DXR_MAX_USB) : 0;
			}
			const int count = edid ? n : n_usb;
			for (int i = 0; i < count; i++) {
				const uint16_t v = edid ? ids[i].man : usb[i].vid;
				const uint16_t id = edid ? ids[i].prod : usb[i].pid;
				if (v != want || id < lo || id > hi) {
					continue;
				}
				if (edid) {
					(void)snprintf(why, why_size, "display EDID %u/%u%s%s (%s confidence)", v, id,
					               note ? " " : "", note ? note : "", high ? "high" : "low");
				} else {
					(void)snprintf(why, why_size, "USB device %04X:%04X%s%s (%s confidence)", v, id,
					               note ? " " : "", note ? note : "", high ? "high" : "low");
				}
				return true;
			}
			continue;
		}
		if (high_only && !high) {
			continue;
		}
		if (strcmp(kind, "registry_dword_min") == 0) {
			const cJSON *min = cJSON_GetObjectItemCaseSensitive(r, "min");
			uint32_t v = 0;
			if (key && val && cJSON_IsNumber(min) && env->reg_dword != NULL &&
			    env->reg_dword(env->user, key, val, &v) && v >= (uint32_t)min->valueint) {
				(void)snprintf(why, why_size, "%s (%s confidence)", note ? note : val,
				               conf ? conf : "?");
				return true;
			}
		} else if (strcmp(kind, "registry_sz_min") == 0) {
			const char *min = jstr(r, "min");
			char path[768], v[64];
			if (key && val && min && env->reg_sz != NULL) {
				(void)snprintf(path, sizeof(path), "%s\\%s", key, val);
				if (env->reg_sz(env->user, path, v, sizeof(v)) && v[0] != '\0' &&
				    dxr_vercmp(v, min) >= 0) {
					(void)snprintf(why, why_size, "%s\\%s = %s (needs >= %s)", key, val, v, min);
					return true;
				}
			}
		} else if (strcmp(kind, "registry_key_exists") == 0) {
			if (key && env->reg_key_exists != NULL && env->reg_key_exists(env->user, key)) {
				(void)snprintf(why, why_size, "registry key %s", key);
				return true;
			}
		} else if (strcmp(kind, "file_exists") == 0) {
			const char *path = jstr(r, "path");
			// An absolute path, no environment expansion: the rule is data
			// from the catalog and must mean the same file for every user.
			if (absolute_path_here(path) && env->file_exists != NULL && env->file_exists(env->user, path)) {
				(void)snprintf(why, why_size, "file %s", path);
				return true;
			}
		} else if (strcmp(kind, "service_exists") == 0) {
			const char *name = jstr(r, "name");
			if (name && env->service_exists != NULL && env->service_exists(env->user, name)) {
				(void)snprintf(why, why_size, "service %s", name);
				return true;
			}
		}
		// A rule of an unknown kind is not matched; neither is a `probe` rule
		// here (dxr_detect_item runs it, after every cheaper rule).
	}
	return false;
}

/*
 * The `probe` detect kind (get_core.h; dxr-get.md § Detection).
 */

const char *
dxr_probe_outcome_name(enum dxr_probe_outcome o)
{
	switch (o) {
	case DXR_PROBE_FOUND: return "found";
	case DXR_PROBE_NONE: return "none";
	case DXR_PROBE_BUSY: return "busy";
	case DXR_PROBE_FAILED: return "failed";
	case DXR_PROBE_TIMEOUT: return "timeout";
	case DXR_PROBE_BAD_OUTPUT: return "bad_output";
	case DXR_PROBE_UNAVAILABLE: return "unavailable";
	case DXR_PROBE_NOT_RUN:
	default: return "not_run";
	}
}

bool
dxr_probe_rule_parse(const cJSON *rule, struct dxr_probe_rule *out)
{
	memset(out, 0, sizeof(*out));
	const char *kind = jstr(rule, "kind");
	if (kind == NULL || strcmp(kind, "probe") != 0) {
		return false;
	}
	out->assets = jobj(rule, "assets");
	if (out->assets == NULL) {
		return false;
	}
	out->timeout_s = DXR_PROBE_TIMEOUT_DEFAULT_S;
	const cJSON *t = cJSON_GetObjectItemCaseSensitive(rule, "timeout_s");
	if (t != NULL) {
		// An integer within bounds; anything else makes the rule malformed (no match).
		if (!cJSON_IsNumber(t) || t->valuedouble < DXR_PROBE_TIMEOUT_MIN_S ||
		    t->valuedouble > DXR_PROBE_TIMEOUT_MAX_S || (double)(unsigned)t->valuedouble != t->valuedouble) {
			return false;
		}
		out->timeout_s = (unsigned)t->valuedouble;
	}
	const char *conf = jstr(rule, "confidence");
	out->high = conf != NULL && strcmp(conf, "high") == 0;
	out->note = jstr(rule, "note");
	return true;
}

int
dxr_probe_platforms(bool native_arm64, const char **out, int max)
{
	int n = 0;
	if (dxr_platform_is_windows()) {
		if (native_arm64 && n < max) {
			out[n++] = DXR_PLATFORM_WINDOWS_ARM64;
		}
		if (n < max) {
			out[n++] = DXR_PLATFORM_WINDOWS;
		}
	} else if (strcmp(dxr_platform(), DXR_PLATFORM_LINUX) == 0 && n < max) {
		out[n++] = DXR_PLATFORM_LINUX;
	}
	return n;
}

static bool
is_lower_hex64(const char *s)
{
	if (s == NULL || strlen(s) != 64) {
		return false;
	}
	for (const char *p = s; *p; p++) {
		if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) {
			return false;
		}
	}
	return true;
}

int
dxr_probe_asset_check(const struct dxr_catalog *c,
                      const cJSON *item,
                      const cJSON *asset,
                      const char *platform,
                      const char *actual_cn,
                      char *reason,
                      size_t reason_size)
{
	reason[0] = '\0';
	const char *sha = jstr(asset, "sha256");
	const cJSON *size = cJSON_GetObjectItemCaseSensitive(asset, "size");
	const cJSON *urls = jarr(asset, "urls");
	bool urls_ok = urls != NULL && cJSON_GetArraySize(urls) > 0;
	const cJSON *u;
	cJSON_ArrayForEach(u, urls)
	{
		urls_ok = urls_ok && cJSON_IsString(u) &&
		          (strncmp(u->valuestring, "https://", 8) == 0 ||
		           (g_allow_file_urls && strncmp(u->valuestring, "file:///", 8) == 0));
	}
	if (asset == NULL || !is_lower_hex64(sha) || !safe_file_name(jstr(asset, "file")) || !cJSON_IsNumber(size) ||
	    size->valuedouble <= 0 || size->valuedouble > DXR_PROBE_MAX_SIZE ||
	    (double)(uint64_t)size->valuedouble != size->valuedouble || !urls_ok) {
		copy(reason, reason_size, "malformed probe entry in the catalog");
		return DXR_GET_VERIFY;
	}
	const cJSON *rv;
	cJSON_ArrayForEach(rv, c->revoked)
	{
		const char *rsha = jstr(rv, "sha256");
		if (rsha != NULL && strcmp(rsha, sha) == 0) {
			copy(reason, reason_size, "this probe build was revoked");
			return DXR_GET_VERIFY;
		}
	}
	const cJSON *sig = jobj(asset, "signature");
	const char *skind = jstr(sig, "kind");
	const char *pub_id = jstr(item, "publisher");
	if (strncmp(platform, "windows-", 8) == 0 && dxr_platform_is_windows()) {
		const char *signer = jstr(sig, "signer");
		if (skind == NULL || strcmp(skind, "authenticode") != 0 || signer == NULL || signer[0] == '\0') {
			(void)snprintf(reason, reason_size, "probe signature kind \"%s\" is not authenticode",
			               skind ? skind : "(none)");
			return DXR_GET_VERIFY;
		}
		// Delegated to THIS item's publisher, under the asset's own platform key.
		const cJSON *delegated = jarr(jobj(jobj(c->publishers, pub_id ? pub_id : ""), "signers"), platform);
		bool found = false;
		const cJSON *d;
		cJSON_ArrayForEach(d, delegated)
		{
			const char *dk = jstr(d, "kind"), *cn = jstr(d, "subject_cn");
			found = found || (dk != NULL && strcmp(dk, "authenticode") == 0 && cn != NULL &&
			                  strcmp(cn, signer) == 0);
		}
		if (!found) {
			(void)snprintf(reason, reason_size,
			               "probe signer \"%s\" is not delegated to publisher \"%s\" for %s", signer,
			               pub_id ? pub_id : "(none)", platform);
			return DXR_GET_VERIFY;
		}
		if (actual_cn != NULL && strcmp(actual_cn, signer) != 0) {
			(void)snprintf(reason, reason_size, "probe Authenticode signer \"%s\" does not match \"%s\"",
			               actual_cn, signer);
			return DXR_GET_VERIFY;
		}
		return DXR_GET_OK;
	}
	if (strcmp(platform, DXR_PLATFORM_LINUX) == 0 && strcmp(dxr_platform(), DXR_PLATFORM_LINUX) == 0) {
		// The detached Ed25519 signature, carried inline (the probe's own
		// release has no `.sig` beside it), by a key delegated to the publisher.
		const char *inline_sig = jstr(sig, "sig");
		if (inline_sig == NULL || inline_sig[0] == '\0') {
			copy(reason, reason_size, "the Linux probe carries no inline signature (signature.sig)");
			return DXR_GET_VERIFY;
		}
		uint8_t pub[32];
		char kid[9];
		return dxr_asset_ed25519_key(c, item, asset, pub, kid, reason, reason_size);
	}
	(void)snprintf(reason, reason_size, "this dxr-get does not run a %s probe", platform);
	return DXR_GET_VERIFY;
}

static void
probe_str(const cJSON *o, const char *k, char *out, size_t n)
{
	copy(out, n, jstr(o, k));
	// One line of text from another program: no control character at all.
	for (unsigned char *p = (unsigned char *)out; *p != '\0'; p++) {
		if (*p < 0x20 || *p == 0x7F) {
			*p = '?';
		}
	}
}

void
dxr_probe_parse_output(
    const char *out, size_t len, bool truncated, bool timed_out, int exit_code, struct dxr_probe_result *r)
{
	r->exit_code = timed_out ? -1 : exit_code;
	r->n_devices = 0;
	r->version[0] = '\0';
	if (timed_out) {
		r->outcome = DXR_PROBE_TIMEOUT;
		copy(r->reason, sizeof(r->reason), "the probe did not finish in time and was stopped");
		return;
	}
	if (truncated || len > DXR_PROBE_MAX_OUTPUT) {
		r->outcome = DXR_PROBE_BAD_OUTPUT;
		(void)snprintf(r->reason, sizeof(r->reason), "the probe printed more than %u bytes",
		               (unsigned)DXR_PROBE_MAX_OUTPUT);
		return;
	}
	cJSON *doc = out != NULL && len > 0 ? cJSON_ParseWithLength(out, len) : NULL;
	const cJSON *schema = cJSON_GetObjectItemCaseSensitive(doc, "schema");
	if (!cJSON_IsObject(doc) || !cJSON_IsNumber(schema) || schema->valuedouble != 1) {
		cJSON_Delete(doc);
		// Exit 2 is "busy" even with nothing readable on stdout.
		if (exit_code == 2) {
			r->outcome = DXR_PROBE_BUSY;
			copy(r->reason, sizeof(r->reason), "the vendor's service holds the device (probe exit 2)");
			return;
		}
		r->outcome = DXR_PROBE_BAD_OUTPUT;
		(void)snprintf(r->reason, sizeof(r->reason),
		               "the probe's output is not a schema-1 JSON object (exit %d)", exit_code);
		return;
	}
	probe_str(doc, "probe", r->version, sizeof(r->version));
	const cJSON *leia = cJSON_GetObjectItemCaseSensitive(doc, "leia");
	const bool leia_true = cJSON_IsTrue(leia), leia_false = cJSON_IsFalse(leia);
	const bool busy = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc, "busy"));
	const cJSON *dev;
	cJSON_ArrayForEach(dev, jarr(doc, "devices"))
	{
		if (!cJSON_IsObject(dev) || r->n_devices >= DXR_PROBE_MAX_DEVICES) {
			continue;
		}
		struct dxr_probe_device *d = &r->devices[r->n_devices++];
		probe_str(dev, "vid", d->vid, sizeof(d->vid));
		probe_str(dev, "pid", d->pid, sizeof(d->pid));
		probe_str(dev, "port", d->port, sizeof(d->port));
		probe_str(dev, "serial", d->serial, sizeof(d->serial));
		probe_str(dev, "product_code", d->product_code, sizeof(d->product_code));
		probe_str(dev, "fw", d->fw, sizeof(d->fw));
		d->identified = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(dev, "identified"));
	}
	cJSON_Delete(doc);
	if (exit_code == 2 || busy) {
		r->outcome = DXR_PROBE_BUSY;
		r->n_devices = 0;
		copy(r->reason, sizeof(r->reason), "the vendor's service holds the device; nothing was asked");
	} else if (exit_code == 0 && leia_true) {
		r->outcome = DXR_PROBE_FOUND;
		(void)snprintf(r->reason, sizeof(r->reason), "%d device(s) found", r->n_devices);
	} else if (exit_code == 1 && leia_false) {
		r->outcome = DXR_PROBE_NONE;
		r->n_devices = 0;
		copy(r->reason, sizeof(r->reason), "no display found");
	} else {
		// Exit 3, an unknown exit code, or an answer that contradicts its exit code.
		r->outcome = DXR_PROBE_FAILED;
		(void)snprintf(r->reason, sizeof(r->reason), "the probe failed (exit %d)", exit_code);
	}
}

void
dxr_probe_evaluate(const struct dxr_catalog *c,
                   const cJSON *item,
                   const cJSON *rule,
                   const struct dxr_probe_ops *ops,
                   struct dxr_probe_result *r)
{
	memset(r, 0, sizeof(*r));
	r->exit_code = -1;
	r->outcome = DXR_PROBE_UNAVAILABLE;
	struct dxr_probe_rule pr;
	if (!dxr_probe_rule_parse(rule, &pr)) {
		copy(r->reason, sizeof(r->reason), "malformed probe rule");
		return;
	}
	const char *plats[4];
	const int np = dxr_probe_platforms(ops->native_arm64, plats, 4);
	const cJSON *asset = NULL;
	for (int i = 0; i < np && asset == NULL; i++) {
		asset = jobj(pr.assets, plats[i]);
		if (asset != NULL) {
			copy(r->platform, sizeof(r->platform), plats[i]);
		}
	}
	if (asset == NULL) {
		(void)snprintf(r->reason, sizeof(r->reason), "the catalog has no probe for %s", dxr_platform());
		return;
	}
	char why[200]; // the reason's prefix fits beside it in r->reason
	if (dxr_probe_asset_check(c, item, asset, r->platform, NULL, why, sizeof(why)) != DXR_GET_OK) {
		(void)snprintf(r->reason, sizeof(r->reason), "refused: %s", why);
		return;
	}
	if (ops->fetch == NULL || ops->run == NULL) {
		copy(r->reason, sizeof(r->reason), "this dxr-get cannot run a probe here");
		return;
	}
	why[0] = '\0';
	if (ops->fetch(ops->user, c, item, asset, r->platform, why, sizeof(why)) != DXR_GET_OK) {
		(void)snprintf(r->reason, sizeof(r->reason), "not fetched: %s", why);
		return;
	}
	char *out = (char *)malloc(DXR_PROBE_MAX_OUTPUT + 1);
	if (out == NULL) {
		copy(r->reason, sizeof(r->reason), "out of memory");
		return;
	}
	size_t len = 0;
	bool truncated = false, timed_out = false;
	int code = -1;
	const char *signer = jstr(jobj(asset, "signature"), "signer");
	why[0] = '\0';
	const int rr = ops->run(ops->user, asset, signer, pr.timeout_s * 1000u, out, DXR_PROBE_MAX_OUTPUT, &len,
	                        &truncated, &timed_out, &code, why, sizeof(why));
	if (rr != DXR_GET_OK) {
		free(out);
		(void)snprintf(r->reason, sizeof(r->reason), "not run: %s", why);
		return;
	}
	dxr_probe_parse_output(out, len, truncated, timed_out, code, r);
	free(out);
}

bool
dxr_probe_definitive(enum dxr_probe_outcome outcome)
{
	return outcome == DXR_PROBE_FOUND || outcome == DXR_PROBE_NONE;
}

bool
dxr_probe_cached(struct dxr_probe_cache *cache,
                 const struct dxr_catalog *c,
                 const cJSON *item,
                 const cJSON *rule,
                 const struct dxr_probe_ops *ops,
                 struct dxr_probe_result *r)
{
	int s = -1;
	for (int i = 0; i < cache->n; i++) {
		if (cache->slot[i].rule == rule) {
			s = i;
			break;
		}
	}
	if (s >= 0 && (dxr_probe_definitive(cache->slot[s].result.outcome) ||
	               cache->slot[s].attempts >= DXR_PROBE_MAX_ATTEMPTS)) {
		*r = cache->slot[s].result;
		return false;
	}
	if (s < 0 && cache->n >= DXR_PROBE_CACHE_SLOTS) {
		// More probe rules than a catalog has any reason to carry: refuse
		// rather than run an unbounded number of programs.
		memset(r, 0, sizeof(*r));
		r->outcome = DXR_PROBE_UNAVAILABLE;
		r->exit_code = -1;
		(void)snprintf(r->reason, sizeof(r->reason), "not run: more than %d probe rules in one run",
		               DXR_PROBE_CACHE_SLOTS);
		return false;
	}
	dxr_probe_evaluate(c, item, rule, ops, r);
	if (s < 0) {
		s = cache->n++;
		cache->slot[s].rule = rule;
		cache->slot[s].item_id = dxr_item_id(item);
		cache->slot[s].attempts = 0;
	}
	cache->slot[s].attempts++;
	cache->slot[s].result = *r;
	return true;
}

bool
dxr_probe_verb_allowed(const char *cmd, bool explicit_probe, bool no_probe)
{
	if (no_probe || cmd == NULL) {
		return false;
	}
	if (strcmp(cmd, "list") == 0 || strcmp(cmd, "outdated") == 0) {
		return explicit_probe;
	}
	return true;
}

void
dxr_probe_evidence(const struct dxr_probe_result *r, const char *note, bool high, char *why, size_t why_size)
{
	int w = snprintf(why, why_size, "probe%s%s:", note ? " " : "", note ? note : "");
	size_t l = w > 0 ? (size_t)w : 0;
	for (int i = 0; i < r->n_devices && l < why_size; i++) {
		const struct dxr_probe_device *d = &r->devices[i];
		if (d->identified) {
			w = snprintf(why + l, why_size - l, "%s %s serial %s (%s:%s)", i ? "," : "",
			             d->product_code[0] ? d->product_code : "?", d->serial[0] ? d->serial : "?", d->vid,
			             d->pid);
		} else {
			w = snprintf(why + l, why_size - l, "%s device %s:%s (identity not read)", i ? "," : "", d->vid,
			             d->pid);
		}
		l += w > 0 ? (size_t)w : 0;
	}
	if (r->n_devices == 0 && l < why_size) {
		w = snprintf(why + l, why_size - l, " display found");
		l += w > 0 ? (size_t)w : 0;
	}
	if (l < why_size) {
		(void)snprintf(why + l, why_size - l, " (%s confidence)", high ? "high" : "low");
	}
}

cJSON *
dxr_probe_result_json(const struct dxr_probe_result *r)
{
	cJSON *o = cJSON_CreateObject();
	const bool ran = r->outcome == DXR_PROBE_FOUND || r->outcome == DXR_PROBE_NONE ||
	                 r->outcome == DXR_PROBE_BUSY || r->outcome == DXR_PROBE_FAILED ||
	                 r->outcome == DXR_PROBE_TIMEOUT || r->outcome == DXR_PROBE_BAD_OUTPUT;
	cJSON_AddBoolToObject(o, "ran", ran);
	cJSON_AddStringToObject(o, "outcome", dxr_probe_outcome_name(r->outcome));
	cJSON_AddStringToObject(o, "reason", r->reason);
	cJSON_AddStringToObject(o, "platform", r->platform);
	if (ran) {
		cJSON_AddNumberToObject(o, "exit_code", r->exit_code);
		cJSON_AddStringToObject(o, "probe_version", r->version);
	}
	cJSON *devs = cJSON_AddArrayToObject(o, "devices");
	for (int i = 0; i < r->n_devices; i++) {
		const struct dxr_probe_device *d = &r->devices[i];
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "vid", d->vid);
		cJSON_AddStringToObject(x, "pid", d->pid);
		cJSON_AddStringToObject(x, "port", d->port);
		cJSON_AddStringToObject(x, "serial", d->serial);
		cJSON_AddStringToObject(x, "product_code", d->product_code);
		cJSON_AddStringToObject(x, "fw", d->fw);
		cJSON_AddBoolToObject(x, "identified", d->identified);
		cJSON_AddItemToArray(devs, x);
	}
	return o;
}

bool
dxr_detect_item(const struct dxr_catalog *c,
                const cJSON *item,
                const struct dxr_env *env,
                bool high_only,
                char *why,
                size_t why_size)
{
	const cJSON *rules = jarr(item, "detect");
	// Cheap rules first: an EDID, USB or registry match (the SR platform's
	// connected-device count among them) means no probe is ever started.
	if (dxr_detect_rules(rules, env, high_only, why, why_size)) {
		return true;
	}
	if (env->probe == NULL) {
		return false;
	}
	const cJSON *r;
	cJSON_ArrayForEach(r, rules)
	{
		struct dxr_probe_rule pr;
		if (!dxr_probe_rule_parse(r, &pr) || (high_only && !pr.high)) {
			continue;
		}
		struct dxr_probe_result res;
		memset(&res, 0, sizeof(res));
		env->probe(env->user, c, item, r, &res);
		if (res.outcome == DXR_PROBE_FOUND) {
			dxr_probe_evidence(&res, pr.note, pr.high, why, why_size);
			return true;
		}
	}
	why[0] = '\0';
	return false;
}

/*
 * Replacing an external prerequisite that is present (`replace`).
 */

bool
dxr_keep_existing_prereqs(const struct dxr_env *env)
{
	uint32_t v = 0;
	return env->reg_dword != NULL && env->reg_dword(env->user, DXR_KEEP_PREREQS_KEY, DXR_KEEP_PREREQS_VALUE, &v) &&
	       v != 0;
}

//! ASCII case-insensitive equality: registry data written by hand may differ in case.
static bool
eq_nocase(const char *a, const char *b)
{
	for (; *a != '\0' && *b != '\0'; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') {
			x = (char)(x - 'A' + 'a');
		}
		if (y >= 'A' && y <= 'Z') {
			y = (char)(y - 'A' + 'a');
		}
		if (x != y) {
			return false;
		}
	}
	return *a == *b;
}

//! ASCII case-insensitive substring test.
static bool
contains_nocase(const char *hay, const char *needle)
{
	const size_t n = strlen(needle);
	for (; *hay != '\0'; hay++) {
		size_t i = 0;
		for (; i < n && hay[i] != '\0'; i++) {
			char x = hay[i], y = needle[i];
			if (x >= 'A' && x <= 'Z') {
				x = (char)(x - 'A' + 'a');
			}
			if (y >= 'A' && y <= 'Z') {
				y = (char)(y - 'A' + 'a');
			}
			if (x != y) {
				break;
			}
		}
		if (i == n) {
			return true;
		}
	}
	return n == 0;
}

//! A plain file name: no directory part, nothing that walks out of the directory.
static bool
plain_file_name(const char *f)
{
	return f != NULL && f[0] != '\0' && strpbrk(f, "\\/:%") == NULL && strcmp(f, ".") != 0 && strcmp(f, "..") != 0;
}

/*!
 * One condition of a `replace.when` group. true only when it is established;
 * a value that cannot be read never makes a copy replaceable. `value` "" names
 * the key's default value.
 */
static bool
replace_condition(const cJSON *r, const struct dxr_env *env, char *why, size_t why_size)
{
	const char *kind = jstr(r, "kind"), *key = jstr(r, "key"), *val = jstr(r, "value");
	char path[768], v[512];
	why[0] = '\0';
	if (kind == NULL || key == NULL || val == NULL || env->reg_sz == NULL) {
		return false;
	}
	(void)snprintf(path, sizeof(path), "%s\\%s", key, val);
	if (strcmp(kind, "registry_sz_equals") == 0) {
		// The string value reads, and is `equals`.
		const char *want = jstr(r, "equals");
		if (want != NULL && env->reg_sz(env->user, path, v, sizeof(v)) && eq_nocase(v, want)) {
			(void)snprintf(why, why_size, "%s = %s", path, v);
			return true;
		}
		return false;
	}
	if (strcmp(kind, "registry_sz_lacks") == 0) {
		// The string value reads, and does not contain `substring` (ASCII case
		// ignored). Unreadable is not "lacks": nothing is established.
		const char *sub = jstr(r, "substring");
		if (sub != NULL && sub[0] != '\0' && env->reg_sz(env->user, path, v, sizeof(v)) &&
		    !contains_nocase(v, sub)) {
			(void)snprintf(why, why_size, "%s = %s (no \"%s\")", path, v, sub);
			return true;
		}
		return false;
	}
	if (strcmp(kind, "registry_sz_below") == 0) {
		// The string value reads as a version (starts with a digit) and is older
		// than `below` (dxr_vercmp: A.B.C, stops at '+' or '-'). An unreadable or
		// non-numeric value is not "below": nothing is established.
		const char *below = jstr(r, "below");
		if (below != NULL && below[0] >= '0' && below[0] <= '9' && env->reg_sz(env->user, path, v, sizeof(v)) &&
		    v[0] >= '0' && v[0] <= '9' && dxr_vercmp(v, below) < 0) {
			(void)snprintf(why, why_size, "%s = %s (older than %s)", path, v, below);
			return true;
		}
		return false;
	}
	if (strcmp(kind, "registry_value_absent") == 0) {
		// The key is there and has no string value of that name.
		if (val[0] != '\0' && env->reg_key_exists != NULL && env->reg_key_exists(env->user, key) &&
		    !env->reg_sz(env->user, path, v, sizeof(v))) {
			(void)snprintf(why, why_size, "%s is not set", path);
			return true;
		}
		return false;
	}
	if (strcmp(kind, "file_absent_in_registry_dir") == 0) {
		// The directory the value names is an absolute path, and `file` is not in it.
		const char *file = jstr(r, "file");
		if (!plain_file_name(file) || env->file_exists == NULL || !env->reg_sz(env->user, path, v, sizeof(v)) ||
		    !absolute_windows_path(v)) {
			return false;
		}
		size_t l = strlen(v);
		while (l > 3 && (v[l - 1] == '\\' || v[l - 1] == '/')) {
			v[--l] = '\0';
		}
		const bool sep = v[l - 1] == '\\' || v[l - 1] == '/';
		char full[800];
		(void)snprintf(full, sizeof(full), "%s%s%s", v, sep ? "" : "\\", file);
		if (!env->file_exists(env->user, full)) {
			(void)snprintf(why, why_size, "no %s in %s", file, v);
			return true;
		}
		return false;
	}
	return false; // a condition of an unknown kind never holds
}

//! One group of `when` holds in full; @p ev gets its evidence.
static bool
when_holds(const cJSON *when, const struct dxr_env *env, char *ev, size_t ev_size)
{
	const cJSON *group;
	cJSON_ArrayForEach(group, when)
	{
		if (!cJSON_IsArray(group) || cJSON_GetArraySize(group) == 0) {
			continue; // an empty group would hold for every copy: never
		}
		bool all = true;
		ev[0] = '\0';
		const cJSON *cond;
		cJSON_ArrayForEach(cond, group)
		{
			char one[256];
			if (!replace_condition(cond, env, one, sizeof(one))) {
				all = false;
				break;
			}
			size_t l = strlen(ev);
			(void)snprintf(ev + l, ev_size - l, "%s%s", l ? ", " : "", one);
		}
		if (all) {
			return true;
		}
	}
	return false;
}

bool
dxr_external_update(const cJSON *ext, const cJSON *asset, const struct dxr_env *env, struct dxr_external_offer *o)
{
	memset(o, 0, sizeof(*o));
	const cJSON *up = jobj(ext, "update");
	const char *build = jstr(up, "build"), *files_in = jstr(up, "files_in"), *name = jstr(ext, "name");
	const char *version = jstr(asset, "version"), *vpath = jstr(jobj(asset, "installed"), "path");
	if (build == NULL || files_in == NULL || version == NULL || vpath == NULL || env->reg_sz == NULL ||
	    !dxr_terms_name_ok(name)) {
		return false;
	}
	char ev[256];
	struct dxr_build have, want;
	if (!when_holds(jarr(up, "when"), env, ev, sizeof(ev)) ||
	    !env->reg_sz(env->user, vpath, o->installed, sizeof(o->installed)) ||
	    !env->reg_sz(env->user, files_in, o->dir, sizeof(o->dir)) || !absolute_windows_path(o->dir) ||
	    strlen(o->dir) <= 3 || !dxr_build_parse(o->installed, &have) || !dxr_build_parse(build, &want)) {
		return false;
	}
	// The build named is the asset's own.
	char base[48];
	(void)snprintf(base, sizeof(base), "%lu.%lu.%lu", want.base[0], want.base[1], want.base[2]);
	if (strcmp(base, version) != 0) {
		return false;
	}
	// An update that was started and never verified. The installer may have
	// written the new version before it failed, so the number alone proves nothing.
	char path[512], started[128];
	(void)snprintf(path, sizeof(path), "HKLM\\" DXR_PENDING_UPDATES_KEY "\\%s", name);
	o->incomplete = env->reg_sz(env->user, path, started, sizeof(started)) && started[0] != '\0';
	if (!dxr_build_newer(&want, &have) && !(o->incomplete && dxr_build_same(&want, &have))) {
		return false;
	}
	o->build = build;
	dxr_build_label(&want, o->build_label, sizeof(o->build_label));
	dxr_build_label(&have, o->installed_label, sizeof(o->installed_label));
	return true;
}

bool
dxr_external_replaceable(const cJSON *ext,
                         const cJSON *asset,
                         const struct dxr_env *env,
                         char *installed,
                         size_t installed_size,
                         char *why,
                         size_t why_size)
{
	char inst[64] = {0};
	why[0] = '\0';
	if (installed != NULL && installed_size > 0) {
		installed[0] = '\0';
	}
	const cJSON *rep = jobj(ext, "replace");
	const cJSON *when = jarr(rep, "when");
	const char *target = jstr(asset, "version");
	if (when == NULL || target == NULL || env->reg_sz == NULL) {
		return false;
	}
	// The installed version, for the guard below: the asset's `installed.path`,
	// or, when the rule names them, the first of `version_from` that reads (a
	// product whose older releases record their version elsewhere).
	const cJSON *from = jarr(rep, "version_from");
	if (from != NULL) {
		const cJSON *f;
		cJSON_ArrayForEach(f, from)
		{
			if (cJSON_IsString(f) && env->reg_sz(env->user, f->valuestring, inst, sizeof(inst)) &&
			    inst[0] != '\0') {
				break;
			}
			inst[0] = '\0';
		}
	} else {
		const char *vpath = jstr(jobj(asset, "installed"), "path");
		if (vpath == NULL || !env->reg_sz(env->user, vpath, inst, sizeof(inst))) {
			inst[0] = '\0';
		}
	}
	if (inst[0] == '\0') {
		return false;
	}
	if (installed != NULL) {
		copy(installed, installed_size, inst);
	}
	// Never a downgrade: a copy newer than the catalog's stays. Equal is
	// replaced, because two editions can carry the same number.
	if (dxr_vercmp(inst, target) > 0) {
		return false;
	}
	char ev[256] = {0};
	if (!when_holds(when, env, ev, sizeof(ev))) {
		return false;
	}
	(void)snprintf(why, why_size, "version %s; %s", inst, ev);
	return true;
}

/*
 * Plan.
 */

/*
 * Third-party licence acceptance (dxr-get.md § Third-party licence acceptance).
 */

static bool
is_hex64(const char *s)
{
	if (s == NULL || strlen(s) != 64) {
		return false;
	}
	for (const char *p = s; *p != '\0'; p++) {
		if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F'))) {
			return false;
		}
	}
	return true;
}

bool
dxr_terms_name_ok(const char *name)
{
	if (name == NULL || name[0] == '\0' || strlen(name) >= 128 || strchr(name, '\\') != NULL) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; p++) {
		if (*p < 0x20 || *p == 0x7F) {
			return false;
		}
	}
	return true;
}

bool
dxr_acceptance_parse(const char *arg, struct dxr_acceptance *out)
{
	memset(out, 0, sizeof(*out));
	const char *eq = arg != NULL ? strrchr(arg, '=') : NULL;
	if (eq == NULL || eq == arg || (size_t)(eq - arg) >= sizeof(out->name) || !is_hex64(eq + 1)) {
		return false;
	}
	memcpy(out->name, arg, (size_t)(eq - arg));
	out->name[eq - arg] = '\0';
	if (!dxr_terms_name_ok(out->name)) {
		return false;
	}
	for (int i = 0; i < 64; i++) {
		char ch = eq[1 + i];
		out->sha256[i] = (ch >= 'A' && ch <= 'F') ? (char)(ch - 'A' + 'a') : ch;
	}
	out->sha256[64] = '\0';
	return true;
}

bool
dxr_terms_accepted(const struct dxr_env *env,
                   const struct dxr_acceptance *accepted,
                   int n_accepted,
                   const char *name,
                   const char *sha256,
                   bool *now)
{
	if (now != NULL) {
		*now = false;
	}
	if (name == NULL || !is_hex64(sha256)) {
		return false; // no hash, nothing anyone could have accepted
	}
	for (int i = 0; i < n_accepted; i++) {
		if (eq_nocase(accepted[i].name, name) && eq_nocase(accepted[i].sha256, sha256)) {
			if (now != NULL) {
				*now = true;
			}
			return true;
		}
	}
	// The evidence of an earlier acceptance of the SAME text: revised terms
	// carry another hash and are asked for again.
	char path[512], got[80];
	if (env == NULL || env->reg_sz == NULL || !dxr_terms_name_ok(name)) {
		return false;
	}
	(void)snprintf(path, sizeof(path), "HKLM\\" DXR_ACCEPTED_TERMS_KEY "\\%s\\Sha256", name);
	return env->reg_sz(env->user, path, got, sizeof(got)) && eq_nocase(got, sha256);
}

const char *
dxr_accepter_pick(const struct dxr_session_user *own, char *out, size_t cap, uint32_t *session)
{
	const struct dxr_session_user *u = own;
	// 0: the services session; 0xFFFFFFFF: no session.
	if (u != NULL && u->known && u->session != 0 && u->session != 0xFFFFFFFFu && u->user[0] != '\0' &&
	    u->user[0] != '\\') {
		copy(out, cap, u->user);
		if (session != NULL) {
			*session = u->session;
		}
		return "session";
	}
	if (cap > 0) {
		out[0] = '\0';
	}
	if (session != NULL) {
		*session = 0;
	}
	return "flag";
}

bool
dxr_terms_copy_name(const char *sha256, char *out, size_t cap)
{
	if (!is_hex64(sha256) || cap < 69) {
		if (cap > 0) {
			out[0] = '\0';
		}
		return false;
	}
	for (int i = 0; i < 64; i++) {
		const char ch = sha256[i];
		out[i] = (ch >= 'A' && ch <= 'F') ? (char)(ch - 'A' + 'a') : ch;
	}
	memcpy(out + 64, ".txt", 5);
	return true;
}

/*!
 * "<who> requires accepting <name>'s licence", or "<name>'s licence must be
 * accepted" when the item is the prerequisite itself (get_terms_text.c has the
 * same rule as dxr_terms_requires; this file links without it).
 */
static void
terms_requires(char *out, size_t cap, const char *who, const char *name)
{
	if (who == NULL || who[0] == '\0' || eq_nocase(who, name)) {
		(void)snprintf(out, cap, "%s's licence must be accepted", name);
	} else {
		(void)snprintf(out, cap, "%s requires accepting %s's licence", who, name);
	}
}

bool
dxr_external_present(const char *item_id, const cJSON *req, const struct dxr_env *env, char *why, size_t why_size)
{
	if (!dxr_detect_rules(jarr(req, "detect"), env, false, why, why_size)) {
		return false;
	}
	const struct dxr_vendor_rule *rule = dxr_vendor_rule_for(item_id, jstr(req, "name"));
	if (rule != NULL && rule->service != NULL && env->service_absent != NULL &&
	    env->service_absent(env->user, rule->service)) {
		(void)snprintf(why, why_size, "files are there, but not its service %s", rule->service);
		return false;
	}
	return true;
}

bool
dxr_find_vendor_setup(const struct dxr_catalog *c,
                      const char *id,
                      struct dxr_vendor_setup *out,
                      const cJSON **req_out,
                      char *why,
                      size_t n)
{
	*req_out = NULL;
	(void)snprintf(why, n, "the catalog names no vendor installer of that id that this dxr-get runs");
	const struct dxr_vendor_rule *rule = dxr_vendor_rule_find(id);
	const cJSON *item = rule != NULL ? dxr_item_find(c, rule->item_id) : NULL;
	const cJSON *r;
	cJSON_ArrayForEach(r, jarr(item, "requires"))
	{
		const char *vid = jstr(jobj(r, "vendor_setup"), "id");
		if (vid == NULL || strcmp(vid, id) != 0) {
			continue;
		}
		if (!dxr_vendor_setup_read(dxr_item_id(item), r, dxr_platform(), out, why, n)) {
			return false;
		}
		*req_out = r;
		return true;
	}
	return false;
}

const cJSON *
dxr_find_terms(const struct dxr_catalog *c, const char *name)
{
	const cJSON *it;
	if (c == NULL || name == NULL) {
		return NULL;
	}
	cJSON_ArrayForEach(it, c->items)
	{
		const cJSON *r;
		cJSON_ArrayForEach(r, jarr(it, "requires"))
		{
			const char *kind = jstr(r, "kind"), *n = jstr(r, "name"), *url = jstr(r, "terms_url");
			if (kind != NULL && strcmp(kind, "external") == 0 && n != NULL && eq_nocase(n, name) &&
			    url != NULL && strncmp(url, "https://", 8) == 0) {
				return r;
			}
		}
	}
	return NULL;
}

cJSON *
dxr_terms_report_json(const struct dxr_terms_report *r)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "name", r->name != NULL ? r->name : "");
	cJSON_AddStringToObject(o, "url", r->url != NULL ? r->url : "");
	if (r->sha256 != NULL) {
		cJSON_AddStringToObject(o, "sha256", r->sha256);
	} else {
		cJSON_AddNullToObject(o, "sha256");
	}
	cJSON_AddNumberToObject(o, "size", r->size);
	if (r->actual_sha256 != NULL && r->actual_sha256[0] != '\0') {
		cJSON_AddStringToObject(o, "actual_sha256", r->actual_sha256);
	} else {
		cJSON_AddNullToObject(o, "actual_sha256");
	}
	const bool verified = r->fetched == DXR_GET_OK;
	cJSON_AddBoolToObject(o, "verified", verified);
	// Accepted means "this exact, verified text was accepted here". A record
	// for the catalog's hash next to bytes that do not match it (or that could
	// not be fetched or shown) is not that: the install refuses (21), and the
	// report must not say otherwise.
	cJSON_AddBoolToObject(o, "accepted", verified && r->code == DXR_GET_OK && r->recorded);
	cJSON_AddBoolToObject(o, "recorded", r->recorded);
	if (r->bytes_base64 != NULL) {
		cJSON_AddStringToObject(o, "bytes_base64", r->bytes_base64);
	}
	if (r->encoding != NULL) {
		cJSON_AddStringToObject(o, "encoding", r->encoding);
	} else {
		cJSON_AddNullToObject(o, "encoding");
	}
	cJSON_AddBoolToObject(o, "displayable", r->encoding != NULL);
	if (r->display_error != NULL) {
		cJSON_AddStringToObject(o, "display_error", r->display_error);
	}
	return o;
}

static const char *const k_state_names[] = {"ok", "missing", "too_old", "not_fetchable", "incompatible"};

struct node
{
	const cJSON *item;
	const char *floor;
	bool needed;
	bool want_latest;
	bool is_target;
	char why[256];
};

struct build
{
	const struct dxr_catalog *c;
	const struct dxr_env *env;
	struct dxr_plan *p;
	bool no_runtime;
	bool prereqs_of_current;
	bool again;
	bool update_prereqs;
	const struct dxr_acceptance *accepted;
	int n_accepted;
	const cJSON *runtime;
	struct node nodes[DXR_MAX_STEPS];
	int n;
	const cJSON *visiting[16];
	int depth;
	const char *rt_floor;
	bool rt_floor_from_range; //!< the floor comes from an item's `runtime.min`
	const cJSON *rt_floor_owner;
};

static void
set_gate(struct dxr_plan *p, int code, const char *reason)
{
	// The first refusal is the one reported; an incompatibility outranks "not fetchable".
	if (p->gate == DXR_GET_OK || (code == DXR_GET_INCOMPATIBLE && p->gate != DXR_GET_INCOMPATIBLE)) {
		p->gate = code;
		copy(p->gate_reason, sizeof(p->gate_reason), reason);
	}
}

static void
raise_floor(struct build *b, const char *floor, bool from_range, const cJSON *owner)
{
	if (floor != NULL && (b->rt_floor == NULL || dxr_vercmp(floor, b->rt_floor) > 0)) {
		b->rt_floor = floor;
		b->rt_floor_from_range = from_range;
		b->rt_floor_owner = owner;
	}
}

static void
collect(struct build *b,
        const cJSON *item,
        const char *floor,
        bool needed,
        bool want_latest,
        bool is_target,
        const char *why);

//! The item's own requirements: a runtime floor, and other items (installed first).
static void
collect_requires(struct build *b, const cJSON *item, bool needed)
{
	char buf[320];
	if (b->depth >= (int)ARRAY_SIZE(b->visiting)) {
		return;
	}
	for (int i = 0; i < b->depth; i++) {
		if (b->visiting[i] == item) {
			(void)snprintf(buf, sizeof(buf), "%s: its requirements form a cycle", dxr_item_label(item));
			if (needed) {
				set_gate(b->p, DXR_GET_NOT_FETCHABLE, buf);
			}
			return;
		}
	}
	b->visiting[b->depth++] = item;
	const cJSON *r;
	cJSON_ArrayForEach(r, jarr(item, "requires"))
	{
		const char *kind = jstr(r, "kind");
		if (kind == NULL) {
			continue;
		}
		if (strcmp(kind, "runtime") == 0) {
			raise_floor(b, dxr_floor_of(jstr(r, "version")), false, item);
		} else if (strcmp(kind, "item") == 0) {
			const cJSON *dep = dxr_item_find(b->c, jstr(r, "id"));
			if (dep == NULL) {
				(void)snprintf(buf, sizeof(buf), "%s requires \"%s\", which is not in the catalog",
				               dxr_item_label(item), jstr(r, "id") ? jstr(r, "id") : "?");
				if (needed) {
					set_gate(b->p, DXR_GET_NOT_FETCHABLE, buf);
				}
				continue;
			}
			(void)snprintf(buf, sizeof(buf), "required by %s", dxr_item_label(item));
			collect(b, dep, dxr_floor_of(jstr(r, "version")), needed, false, false, buf);
		}
	}
	// `runtime.min` is the same statement as a runtime requirement.
	raise_floor(b, jstr(jobj(item, "runtime"), "min"), true, item);
	b->depth--;
}

static void
collect(struct build *b,
        const cJSON *item,
        const char *floor,
        bool needed,
        bool want_latest,
        bool is_target,
        const char *why)
{
	if (item == b->runtime && !is_target) {
		raise_floor(b, floor, false, item); // the runtime as a prerequisite item is a floor
		return;
	}
	for (int i = 0; i < b->n; i++) {
		if (b->nodes[i].item == item) {
			if (floor != NULL && (b->nodes[i].floor == NULL || dxr_vercmp(floor, b->nodes[i].floor) > 0)) {
				b->nodes[i].floor = floor;
			}
			b->nodes[i].needed = b->nodes[i].needed || needed;
			return;
		}
	}
	collect_requires(b, item, needed); // requirements first: they install before the item
	if (b->n >= DXR_MAX_STEPS) {
		return;
	}
	struct node *nd = &b->nodes[b->n++];
	memset(nd, 0, sizeof(*nd));
	nd->item = item;
	nd->floor = floor;
	nd->needed = needed;
	nd->want_latest = want_latest;
	nd->is_target = is_target;
	copy(nd->why, sizeof(nd->why), why);
}

static void
append_reason(struct dxr_step *s, const char *text)
{
	size_t l = strlen(s->reason);
	(void)snprintf(s->reason + l, sizeof(s->reason) - l, "%s%s", l ? "; " : "", text);
}

/*!
 * State of one item against a floor. @p want_latest: also act when the catalog has a newer version.
 * @p again: also act when it is current (dxr_plan_opts::again).
 */
static void
plan_step(struct build *b, const cJSON *item, const char *floor, bool want_latest, bool again, struct dxr_step *s)
{
	memset(s, 0, sizeof(*s));
	s->kind = DXR_STEP_ITEM;
	s->item = item;
	s->hash_match = -1;
	copy(s->component, sizeof(s->component), dxr_item_legacy_name(item));
	copy(s->id, sizeof(s->id), dxr_item_id(item));
	copy(s->label, sizeof(s->label), dxr_item_label(item));
	const cJSON *asset = dxr_item_asset(item);
	const char *target = jstr(asset, "version");
	s->asset = asset;
	s->target = target;
	const cJSON *sz = asset ? cJSON_GetObjectItemCaseSensitive(asset, "size") : NULL;
	s->size = cJSON_IsNumber(sz) ? sz->valuedouble : 0;
	if (floor != NULL) {
		(void)snprintf(s->required, sizeof(s->required), ">=%s", floor);
	}
	const bool have = dxr_installed_version(b->env, item, s->installed, sizeof(s->installed));

	// Same hash as the one installed? Only a receipt knows, and only while it
	// still describes the version that is on the machine.
	struct dxr_receipt rc;
	const char *sha = jstr(asset, "sha256");
	if (have && sha != NULL && b->env->receipt != NULL && b->env->receipt(b->env->user, s->id, &rc) &&
	    rc.sha256[0] != '\0' && dxr_vercmp(rc.version, s->installed) == 0) {
		s->hash_match = strcmp(rc.sha256, sha) == 0 ? 1 : 0;
	}
	s->current = have && target != NULL && dxr_vercmp(s->installed, target) == 0;
	s->rebuild = s->current && ((want_latest && s->hash_match == 0) || again);

	if (!have) {
		s->state = DXR_ST_MISSING;
	} else if (floor != NULL && dxr_vercmp(s->installed, floor) < 0) {
		s->state = DXR_ST_TOO_OLD;
	} else if (again || (want_latest && target != NULL && (dxr_vercmp(s->installed, target) < 0 || s->rebuild))) {
		s->state = DXR_ST_TOO_OLD;
		if (s->rebuild) {
			append_reason(s, again ? "the same version, installed again"
			                       : "same version, different build than the one installed");
		}
	} else {
		s->state = DXR_ST_OK;
		return;
	}
	// Fetchable only if the catalog offers a version that satisfies the floor
	// and is not a downgrade.
	if (target == NULL || (floor != NULL && dxr_vercmp(target, floor) < 0) ||
	    (have && !s->rebuild && dxr_vercmp(target, s->installed) <= 0)) {
		const cJSON *listing = jobj(platform_asset(item), "listing");
		if (listing != NULL && jstr(listing, "url") != NULL) {
			char buf[300];
			(void)snprintf(buf, sizeof(buf), "listed only, get it from %s", jstr(listing, "url"));
			append_reason(s, buf);
		} else {
			append_reason(s, target == NULL ? no_build_text()
			                                : "the catalog's version does not satisfy the requirement");
		}
		s->state = DXR_ST_NOT_FETCHABLE;
		return;
	}
	char why[256];
	if (dxr_asset_check(b->c, item, asset, NULL, why, sizeof(why)) != DXR_GET_OK) {
		append_reason(s, why);
		s->state = DXR_ST_NOT_FETCHABLE;
	}
}

//! Class ABI majors the runtime at @p rt_eff implements. false when nothing says.
static bool
runtime_abi(struct build *b, const char *item_class, const char *rt_eff, bool rt_moves, int *lo, int *hi)
{
	uint32_t v = 0;
	if (!rt_moves && b->env->assume_runtime != NULL) {
		// An assumed runtime: only the caller knows what it implements. What
		// the registry says describes the runtime that is installed NOW.
		for (int i = 0; i < b->env->n_assume_abi; i++) {
			if (strcmp(b->env->assume_abi[i].item_class, item_class) == 0) {
				*lo = *hi = b->env->assume_abi[i].major;
				return true;
			}
		}
	} else if (!rt_moves && b->env->reg_dword != NULL && b->env->reg_sz != NULL) {
		// The installed runtime publishes its own majors; that is the truth
		// while the runtime is not being replaced in this pass -- and only
		// while the values are that runtime's. An older runtime installed over
		// a newer one does not know the Abi key and leaves it behind, so the
		// values carry the version that wrote them, and a stamp that is absent
		// or names another version means "nothing says": not checked.
		char stamp[64];
		if (rt_eff != NULL && b->env->reg_sz(b->env->user, RUNTIME_ABI_STAMP, stamp, sizeof(stamp)) &&
		    strcmp(stamp, rt_eff) == 0 && b->env->reg_dword(b->env->user, RUNTIME_ABI_KEY, item_class, &v)) {
			*lo = *hi = (int)v;
			return true;
		}
	}
	// Otherwise the catalog's runtime item describes exactly one version.
	const cJSON *rt = b->runtime;
	const char *ver = jstr(dxr_item_asset(rt), "version");
	const cJSON *range = jobj(jobj(rt, "abi"), item_class);
	const cJSON *mn = range ? cJSON_GetObjectItemCaseSensitive(range, "min") : NULL;
	const cJSON *mx = range ? cJSON_GetObjectItemCaseSensitive(range, "max") : NULL;
	if (ver != NULL && rt_eff != NULL && rt_eff[0] != '\0' && dxr_vercmp(ver, rt_eff) == 0 && cJSON_IsNumber(mn) &&
	    cJSON_IsNumber(mx)) {
		*lo = mn->valueint;
		*hi = mx->valueint;
		return true;
	}
	return false;
}

/*!
 * Does the item's `runtime` range or class ABI range exclude the runtime this
 * machine has (or will have after this plan)? true = excluded, with the
 * reason. @p note receives what could not be checked.
 */
static bool
incompatible(struct build *b,
             const cJSON *item,
             const char *rt_eff,
             bool rt_moves,
             char *reason,
             size_t reason_size,
             char *note,
             size_t note_size)
{
	reason[0] = '\0';
	note[0] = '\0';
	const cJSON *range = jobj(item, "runtime");
	const char *mn = jstr(range, "min"), *mx = jstr(range, "max");
	const bool have_rt = rt_eff != NULL && rt_eff[0] != '\0';
	if (have_rt && mx != NULL && dxr_vercmp(rt_eff, mx) > 0) {
		(void)snprintf(
		    reason, reason_size,
		    "%s works with DisplayXR runtime %s%s%s up to %s; this machine %s %s (the runtime is never "
		    "downgraded to fit)",
		    dxr_item_label(item), mn ? "from " : "", mn ? mn : "", mn ? "" : "versions", mx,
		    rt_moves ? "would get" : "has", rt_eff);
		return true;
	}
	if (have_rt && mn != NULL && dxr_vercmp(rt_eff, mn) < 0) {
		(void)snprintf(reason, reason_size, "%s needs DisplayXR runtime %s or newer; this machine %s %s",
		               dxr_item_label(item), mn, rt_moves ? "would get" : "has", rt_eff);
		return true;
	}
	const cJSON *abi = jobj(item, "abi");
	const cJSON *e;
	cJSON_ArrayForEach(e, abi)
	{
		const cJSON *lo = cJSON_GetObjectItemCaseSensitive(e, "min");
		const cJSON *hi = cJSON_GetObjectItemCaseSensitive(e, "max");
		if (e->string == NULL || !cJSON_IsNumber(lo) || !cJSON_IsNumber(hi)) {
			continue;
		}
		int rlo = 0, rhi = 0;
		if (!have_rt || !runtime_abi(b, e->string, rt_eff, rt_moves, &rlo, &rhi)) {
			(void)snprintf(note, note_size, "%s ABI not checked: the runtime does not publish it",
			               e->string);
			continue;
		}
		if (hi->valueint < rlo || lo->valueint > rhi) {
			char want[32], got[32];
			if (lo->valueint == hi->valueint) {
				(void)snprintf(want, sizeof(want), "%d", lo->valueint);
			} else {
				(void)snprintf(want, sizeof(want), "%d to %d", lo->valueint, hi->valueint);
			}
			if (rlo == rhi) {
				(void)snprintf(got, sizeof(got), "%d", rlo);
			} else {
				(void)snprintf(got, sizeof(got), "%d to %d", rlo, rhi);
			}
			(void)snprintf(
			    reason, reason_size,
			    "%s is built for %s ABI %s; DisplayXR runtime %s implements %s, and would refuse to "
			    "load it",
			    dxr_item_label(item), e->string, want, rt_eff, got);
			return true;
		}
	}
	return false;
}

static double
number_of(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
	return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

//! What the download cache does not hold of @p asset, @p size bytes in all.
static double
still_to_fetch(const struct dxr_env *env, const cJSON *asset, double size)
{
	const char *sha = jstr(asset, "sha256"), *file = jstr(asset, "file");
	if (env->cached_bytes == NULL || sha == NULL || file == NULL) {
		return size;
	}
	const double got = (double)env->cached_bytes(env->user, sha, file, (uint64_t)size);
	return got >= size ? 0 : size - got;
}

//! What is still to fetch for each step, and the plan's totals. Run once, when the steps are final.
static void
cache_and_totals(const struct dxr_env *env, struct dxr_plan *p)
{
	p->total_size = 0;
	p->total_download = 0;
	p->todo = 0;
	for (int i = 0; i < p->n; i++) {
		struct dxr_step *s = &p->steps[i];
		s->download = s->size;
		if (!dxr_step_needs_work(s)) {
			continue;
		}
		s->download = still_to_fetch(env, s->asset, s->size);
		p->total_size += s->size;
		p->total_download += s->download;
		p->todo++;
	}
}

static void
push_step(struct build *b, const struct dxr_step *s)
{
	if (b->p->n < DXR_MAX_STEPS) {
		b->p->steps[b->p->n++] = *s;
	}
}

//! `--no-runtime`: the runtime step that would need an installer run is refused instead.
static void
refuse_runtime_step(struct build *b, struct dxr_step *s, const char *who)
{
	char buf[640];
	if (b->rt_floor != NULL && s->installed[0] != '\0') {
		(void)snprintf(buf, sizeof(buf),
		               "%s needs DisplayXR runtime %s or newer; this machine has %s, and the runtime is not "
		               "installed or upgraded in this run (--no-runtime)",
		               who, b->rt_floor, s->installed);
	} else if (s->installed[0] != '\0') {
		(void)snprintf(buf, sizeof(buf),
		               "DisplayXR runtime %s is installed, and the runtime is not upgraded in this run "
		               "(--no-runtime)",
		               s->installed);
	} else {
		(void)snprintf(buf, sizeof(buf),
		               "%s needs the DisplayXR runtime, which is not installed, and the runtime is not "
		               "installed in this run (--no-runtime)",
		               who);
	}
	s->state = DXR_ST_NOT_FETCHABLE;
	copy(s->reason, sizeof(s->reason), "not installed or upgraded in this run (--no-runtime)");
	set_gate(b->p, DXR_GET_INCOMPATIBLE, buf);
}

/*!
 * The item's external prerequisites: detected and reported, and, for one that
 * carries its own installer asset and is absent, planned as a step that runs
 * before the item. @p install_assets: the item is going to be installed (by
 * this plan or by the caller), so an absent prerequisite's asset is wanted.
 *
 * A prerequisite that names its licence (`terms_url`) is installed, updated
 * or replaced only when that exact text (`terms_sha256`) is accepted: passed
 * with `--accept-license`, or recorded on this machine. Otherwise, for a
 * @p needed item the plan stops (`needs_acceptance`, exit 44); for an item
 * that is not needed (a detected one) nothing of it is installed, and true is
 * returned so the caller leaves the item out too.
 */
static bool
plan_externals(struct build *b, const cJSON *item, bool install_assets, bool needed, bool missing_only)
{
	bool blocked = false;
	const cJSON *r;
	cJSON_ArrayForEach(r, jarr(item, "requires"))
	{
		const char *kind = jstr(r, "kind");
		if (kind == NULL || strcmp(kind, "external") != 0) {
			continue;
		}
		const char *name = jstr(r, "name") ? jstr(r, "name") : "(unnamed prerequisite)";
		const cJSON *asset = jobj(jobj(r, "asset"), dxr_platform());
		char why[256], rwhy[256], inst[64] = {0};
		const bool met = dxr_external_present(dxr_item_id(item), r, b->env, why, sizeof(why));
		// A copy that is present may be one the catalog replaces (`replace`):
		// an internal or research edition, never one newer than the catalog's.
		const bool replaceable =
		    met && asset != NULL &&
		    dxr_external_replaceable(r, asset, b->env, inst, sizeof(inst), rwhy, sizeof(rwhy));
		const bool keep = replaceable && dxr_keep_existing_prereqs(b->env);
		// The licence gate applies to every prerequisite this platform could
		// install (fail closed): one with no `terms_url`, one that is not https,
		// or one with no hash of its text names no licence anyone can accept,
		// so it is not installable. Third-party software is never installed
		// without its licence being accepted.
		const cJSON *terms_j = cJSON_GetObjectItemCaseSensitive(r, "terms_url");
		const bool names_terms = asset != NULL && terms_j != NULL && !cJSON_IsNull(terms_j);
		const char *terms = jstr(r, "terms_url");
		const bool has_terms = names_terms && terms != NULL && strncmp(terms, "https://", 8) == 0;
		const char *terms_sha = jstr(r, "terms_sha256");
		const char *terms_bad = asset == NULL  ? NULL
		                        : !names_terms ? "the catalog names no licence for it"
		                        : !has_terms   ? "the catalog names its licence at an address that is not https"
		                        : !is_hex64(terms_sha)
		                            ? "the catalog names its licence but not the hash of its text"
		                            : NULL;
		bool accepted_now = false;
		const bool accepted =
		    has_terms && terms_bad == NULL &&
		    dxr_terms_accepted(b->env, b->accepted, b->n_accepted, name, terms_sha, &accepted_now);
		// Or one of which the catalog has a newer public build (`update`). Offered
		// only when it could be installed, and never on a machine that keeps what
		// it has. Reported always, done only when asked for (update_prereqs).
		struct dxr_external_offer offer = {0};
		char uwhy[256];
		const bool updatable = met && asset != NULL && !replaceable && terms_bad == NULL &&
		                       !dxr_keep_existing_prereqs(b->env) &&
		                       dxr_external_update(r, asset, b->env, &offer) &&
		                       dxr_asset_check(b->c, item, asset, NULL, uwhy, sizeof(uwhy)) == DXR_GET_OK;
		const bool update = updatable && b->update_prereqs;
		struct dxr_prereq *q = NULL;
		int qi = -1;
		if (b->p->n_prereqs < DXR_MAX_PREREQS) {
			qi = b->p->n_prereqs;
			q = &b->p->prereqs[b->p->n_prereqs++];
			memset(q, 0, sizeof(*q));
			copy(q->name, sizeof(q->name), name);
			copy(q->for_id, sizeof(q->for_id), dxr_item_id(item));
			copy(q->info_url, sizeof(q->info_url), jstr(r, "info_url"));
			if (has_terms) {
				copy(q->terms_url, sizeof(q->terms_url), terms);
				if (is_hex64(terms_sha)) {
					for (int i = 0; i < 64; i++) {
						const char ch = terms_sha[i];
						q->terms_sha256[i] =
						    (ch >= 'A' && ch <= 'F') ? (char)(ch - 'A' + 'a') : ch;
					}
				}
				const cJSON *tsz = cJSON_GetObjectItemCaseSensitive(r, "terms_size");
				q->terms_size = cJSON_IsNumber(tsz) && tsz->valuedouble > 0 ? tsz->valuedouble : 0;
				q->terms_accepted = accepted;
				q->accepted_now = accepted_now;
			}
			copy(q->evidence, sizeof(q->evidence), replaceable ? rwhy : why);
			q->met = met;
			q->installable = asset != NULL && terms_bad == NULL;
			q->replaceable = replaceable;
			if (replaceable) {
				copy(q->notice, sizeof(q->notice), jstr(jobj(r, "replace"), "notice"));
			}
			q->updatable = updatable;
			if (updatable) {
				q->offer = offer;
				q->update_size = number_of(asset, "size");
				q->update_download = still_to_fetch(b->env, asset, q->update_size);
			}
			q->action = DXR_PRE_NONE;
			if (!met) {
				char vwhy[200];
				q->has_vendor_setup = dxr_vendor_setup_read(dxr_item_id(item), r, dxr_platform(),
				                                            &q->vendor_setup, vwhy, sizeof(vwhy));
			}
		}
		// Installed when absent. A present one only when the catalog replaces
		// its edition, and only while the item itself is being installed, or when
		// the caller asked for its update: the catalog never reaches for a
		// prerequisite on its own.
		if (asset == NULL || !install_assets || (met && !update && (!replaceable || missing_only))) {
			continue;
		}
		if (keep) {
			if (q != NULL) {
				q->action = DXR_PRE_KEEP; // this machine's setting: nothing present is replaced
			}
			continue;
		}
		struct dxr_step s;
		memset(&s, 0, sizeof(s));
		s.kind = DXR_STEP_EXTERNAL;
		s.item = item;
		s.asset = asset;
		s.hash_match = -1;
		s.needed = true;
		s.prereq = qi;
		copy(s.component, sizeof(s.component), name);
		copy(s.id, sizeof(s.id), dxr_item_id(item));
		copy(s.label, sizeof(s.label), name);
		s.target = jstr(asset, "version");
		const cJSON *sz = cJSON_GetObjectItemCaseSensitive(asset, "size");
		s.size = cJSON_IsNumber(sz) ? sz->valuedouble : 0;
		s.state = met ? DXR_ST_TOO_OLD : DXR_ST_MISSING;
		s.replace = met && !update;
		s.update = update;
		if (met) {
			copy(s.installed, sizeof(s.installed), update ? offer.installed : inst);
		}
		if (update) {
			s.target = offer.build; // whole: both builds can share A.B.C
		}
		(void)snprintf(s.reason, sizeof(s.reason), "prerequisite of %s", dxr_item_label(item));
		if (update) {
			append_reason(&s, offer.incomplete ? "its last update did not finish"
			                                   : "the catalog has a newer build");
		} else if (met) {
			append_reason(&s,
			              "the copy on this machine is an edition the catalog replaces with its own build");
		}
		// Signed by a signer delegated to the same publisher, like any asset.
		bool fetchable = dxr_asset_check(b->c, item, asset, NULL, why, sizeof(why)) == DXR_GET_OK;
		if (fetchable && terms_bad != NULL) {
			// A licence of no definite text, or at no address it can be checked
			// at, cannot be accepted: never installed.
			copy(why, sizeof(why), terms_bad);
			fetchable = false;
		}
		if (!fetchable) {
			if (met) {
				continue; // the copy that is there works: it stays, and nothing is reported missing
			}
			append_reason(&s, why);
			s.state = DXR_ST_NOT_FETCHABLE;
		}
		if (q != NULL && dxr_step_needs_work(&s)) {
			q->action = met ? DXR_PRE_UPDATE : DXR_PRE_INSTALL;
		}
		if (dxr_step_needs_work(&s) && has_terms && !accepted) {
			if (q != NULL) {
				q->needs_acceptance = true;
			}
			char note[640];
			(void)snprintf(note, sizeof(note), "requires accepting %s's licence: %s", name, terms);
			append_reason(&s, note);
			if (!needed) {
				blocked = true; // a detected item: left out, with its prerequisite
				continue;
			}
			b->p->needs_acceptance++;
		}
		push_step(b, &s);
	}
	return blocked;
}

static void
build_plan(const struct dxr_catalog *c,
           const struct dxr_env *env,
           const char *for_name,
           const cJSON *const *targets,
           const char *const *whys,
           int n_targets,
           const char *min_runtime,
           enum dxr_plan_mode mode,
           const struct dxr_plan_opts *opts,
           struct dxr_plan *p)
{
	// Too large for the stack of a small tool.
	static struct build bs;
	struct build *b = &bs;
	memset(b, 0, sizeof(*b));
	memset(p, 0, sizeof(*p));
	p->for_name = for_name;
	p->schema = c->schema;
	b->c = c;
	b->env = env;
	b->p = p;
	b->no_runtime = opts != NULL && opts->no_runtime;
	b->accepted = opts != NULL ? opts->accepted : NULL;
	b->n_accepted = opts != NULL ? opts->n_accepted : 0;
	b->prereqs_of_current = opts != NULL && opts->prereqs_of_current && mode == DXR_PLAN_INSTALL;
	b->again = opts != NULL && opts->again && mode == DXR_PLAN_INSTALL;
	b->update_prereqs = opts != NULL && opts->update_prereqs && mode == DXR_PLAN_INSTALL;
	b->runtime = dxr_runtime_item(c);
	const cJSON *x = n_targets == 1 ? targets[0] : NULL;
	char buf[640], note[160];

	if (mode == DXR_PLAN_ENSURE) {
		if (x != NULL) {
			collect_requires(b, x, true);
		}
		// The caller's own floor replaces the catalog's for X (schema-1 contract).
		if (min_runtime != NULL) {
			b->rt_floor = min_runtime;
			b->rt_floor_from_range = false;
			b->rt_floor_owner = x;
		}
		// Hardware items: positive evidence only (a high-confidence rule).
		const cJSON *it;
		cJSON_ArrayForEach(it, c->items)
		{
			char why[256];
			// A research item is never selected without being asked for by name
			// (§5.6.6), whatever its catalog entry says about detection.
			if (it == x || it == b->runtime || dxr_item_find(c, dxr_item_id(it)) != it ||
			    dxr_item_research(it) || !dxr_detect_item(c, it, env, true, why, sizeof(why))) {
				continue;
			}
			(void)snprintf(buf, sizeof(buf), "detected: %s", why);
			collect(b, it, NULL, false, false, false, buf);
		}
	} else {
		for (int i = 0; i < n_targets; i++) {
			collect(b, targets[i], NULL, true, true, true, whys != NULL && whys[i] != NULL ? whys[i] : "");
		}
		raise_floor(b, min_runtime, false, x);
	}

	// The runtime first. `ensure-for` always looks at it (schema-1 contract);
	// `install` only when something asks for a floor.
	const bool x_is_runtime = x != NULL && x == b->runtime;
	char rt_eff[64] = {0};
	bool rt_moves = false;
	if (!x_is_runtime && (mode == DXR_PLAN_ENSURE || b->rt_floor != NULL)) {
		struct dxr_step s;
		if (b->runtime != NULL) {
			plan_step(b, b->runtime, b->rt_floor, false, false, &s);
		} else {
			// No runtime item in the catalog: it can still be present.
			memset(&s, 0, sizeof(s));
			s.hash_match = -1;
			copy(s.component, sizeof(s.component), "runtime");
			copy(s.id, sizeof(s.id), "runtime");
			copy(s.label, sizeof(s.label), "DisplayXR runtime");
			if (b->rt_floor != NULL) {
				(void)snprintf(s.required, sizeof(s.required), ">=%s", b->rt_floor);
			}
			const bool have = runtime_installed(env, s.installed, sizeof(s.installed));
			if (!have || (b->rt_floor != NULL && dxr_vercmp(s.installed, b->rt_floor) < 0)) {
				s.state = DXR_ST_NOT_FETCHABLE;
				copy(s.reason, sizeof(s.reason), no_build_text());
			}
		}
		s.needed = true;
		if (b->no_runtime && dxr_step_needs_work(&s)) {
			refuse_runtime_step(b, &s,
			                    b->rt_floor_owner != NULL ? dxr_item_label(b->rt_floor_owner)
			                                              : (for_name ? for_name : "this item"));
		}
		rt_moves = dxr_step_needs_work(&s);
		copy(rt_eff, sizeof(rt_eff), rt_moves ? s.target : s.installed);
		if (s.state == DXR_ST_NOT_FETCHABLE) {
			if (b->rt_floor_from_range && b->rt_floor_owner != NULL) {
				(void)snprintf(
				    buf, sizeof(buf),
				    "%s needs DisplayXR runtime %s or newer; this machine has %s and the catalog "
				    "offers %s",
				    dxr_item_label(b->rt_floor_owner), b->rt_floor,
				    s.installed[0] ? s.installed : "none", s.target ? s.target : "none");
				set_gate(p, DXR_GET_INCOMPATIBLE, buf);
			} else {
				(void)snprintf(buf, sizeof(buf), "%s: %s", s.label, s.reason);
				set_gate(p, DXR_GET_NOT_FETCHABLE, buf);
			}
		}
		push_step(b, &s);
	} else if (b->runtime != NULL) {
		(void)dxr_installed_version(env, b->runtime, rt_eff, sizeof(rt_eff));
	} else {
		(void)runtime_installed(env, rt_eff, sizeof(rt_eff));
	}

	// `ensure-for X`: X itself is the caller's to install, but whether it can
	// work here, and what it needs from outside, is this plan's to say.
	if (mode == DXR_PLAN_ENSURE && x != NULL && !x_is_runtime) {
		if (incompatible(b, x, rt_eff, rt_moves, buf, sizeof(buf), note, sizeof(note))) {
			set_gate(p, DXR_GET_INCOMPATIBLE, buf);
		}
		(void)plan_externals(b, x, true, true, false);
	}

	for (int i = 0; i < b->n; i++) {
		const struct node *nd = &b->nodes[i];
		struct dxr_step s;
		// A detected item follows the runtime: a new runtime makes an older
		// plug-in ABI-stale, and the catalog's pins are a matched set.
		// Otherwise it is installed only when absent.
		const bool is_runtime = nd->item == b->runtime;
		plan_step(b, nd->item, nd->floor, nd->want_latest || (!nd->needed && rt_moves),
		          b->again && nd->is_target && !is_runtime, &s);
		s.needed = nd->needed;
		s.is_target = nd->is_target;
		if (nd->why[0] != '\0') {
			append_reason(&s, nd->why);
		}
		if (is_runtime) {
			if (b->no_runtime && dxr_step_needs_work(&s)) {
				refuse_runtime_step(b, &s, s.label);
			}
			rt_moves = dxr_step_needs_work(&s);
			copy(rt_eff, sizeof(rt_eff), rt_moves ? s.target : s.installed);
		} else if (incompatible(b, nd->item, rt_eff, rt_moves, buf, sizeof(buf), note, sizeof(note))) {
			s.state = DXR_ST_INCOMPATIBLE;
			copy(s.reason, sizeof(s.reason), buf);
			if (nd->needed) {
				set_gate(p, DXR_GET_INCOMPATIBLE, buf);
			}
		} else if (note[0] != '\0') {
			append_reason(&s, note);
		}
		if (s.state == DXR_ST_NOT_FETCHABLE && nd->needed) {
			(void)snprintf(buf, sizeof(buf), "%s: %s", s.label, s.reason);
			set_gate(p, DXR_GET_NOT_FETCHABLE, buf);
		}
		// A named item that is current still gets a MISSING prerequisite when the
		// caller asks (`install <id>`, prereqs_of_current): accepting a licence
		// later must be able to install what was declined.
		const bool item_work = dxr_step_needs_work(&s);
		const bool current_target =
		    !item_work && b->prereqs_of_current && nd->is_target && s.state == DXR_ST_OK && !is_runtime;
		const int steps_before = b->p->n;
		if (plan_externals(b, nd->item, item_work || current_target, nd->needed, current_target)) {
			// Not needed (detected hardware), and a prerequisite's licence is not
			// accepted: the item is left out with it, and the rest goes on.
			s.state = DXR_ST_NOT_FETCHABLE;
			s.left_for_acceptance = true;
			append_reason(&s, "a prerequisite's licence is not accepted");
			p->skipped_for_acceptance++; // the caller is told: plan JSON `left_out_for_acceptance`
		}
		if (current_target) {
			for (int k = steps_before; k < b->p->n; k++) {
				if (dxr_step_needs_work(&b->p->steps[k])) {
					p->prerequisites_only = true;
				}
			}
		}
		push_step(b, &s);
	}
	cache_and_totals(env, p);
}

void
dxr_make_plan(const struct dxr_catalog *c,
              const struct dxr_env *env,
              const char *for_name,
              const char *min_runtime,
              enum dxr_plan_mode mode,
              const struct dxr_plan_opts *opts,
              struct dxr_plan *p)
{
	const cJSON *x = dxr_item_find(c, for_name);
	if (mode == DXR_PLAN_INSTALL && x == NULL) {
		memset(p, 0, sizeof(*p));
		p->for_name = for_name;
		p->schema = c->schema;
		(void)snprintf(p->gate_reason, sizeof(p->gate_reason), "\"%s\" is not in the catalog",
		               for_name ? for_name : "");
		p->gate = DXR_GET_NOT_FETCHABLE;
		return;
	}
	build_plan(c, env, for_name, &x, NULL, 1, min_runtime, mode, opts, p);
}

void
dxr_make_default_plan(const struct dxr_catalog *c,
                      const struct dxr_env *env,
                      const struct dxr_plan_opts *opts,
                      struct dxr_plan *p)
{
	static struct dxr_plan one;
	static struct dxr_step skipped[DXR_MAX_STEPS];
	static struct dxr_prereq pending[DXR_MAX_PREREQS];
	int n_pending = 0, n_for_acceptance = 0;
	static char whys[DXR_MAX_STEPS][256];
	const cJSON *targets[DXR_MAX_STEPS];
	const char *why_ptrs[DXR_MAX_STEPS];
	int n = 0, n_skipped = 0;
	const cJSON *it;
	cJSON_ArrayForEach(it, c->items)
	{
		const char *id = dxr_item_id(it);
		const cJSON *rec = cJSON_GetObjectItemCaseSensitive(it, "recommended");
		char why[200];
		if (id == NULL || dxr_item_find(c, id) != it || it == dxr_runtime_item(c) || n >= DXR_MAX_STEPS) {
			continue;
		}
		// §5.6.6: a research item (`research: true`, the model builder) is never
		// in the default set: not recommended, not by detection, even if a
		// catalog says so. It installs only when the user names it.
		if (dxr_item_research(it)) {
			continue;
		}
		// Hardware evidence outranks the recommendation as the stated reason.
		if (dxr_detect_item(c, it, env, true, why, sizeof(why))) {
			(void)snprintf(whys[n], sizeof(whys[n]), "detected: %s", why);
		} else if (cJSON_IsTrue(rec)) {
			copy(whys[n], sizeof(whys[n]), "recommended");
		} else {
			continue;
		}
		// Judged alone first, so one item that cannot be installed here does
		// not raise a floor, or set a refusal, for the rest of the set.
		dxr_make_plan(c, env, id, NULL, DXR_PLAN_INSTALL, opts, &one);
		if (one.gate == DXR_GET_OK && one.needs_acceptance > 0) {
			// A prerequisite's licence is not accepted: this item is left out,
			// and its prerequisite rows are kept so the caller can say which.
			struct dxr_step *s = &skipped[n_skipped++];
			memset(s, 0, sizeof(*s));
			s->hash_match = -1;
			for (int i = 0; i < one.n; i++) {
				if (one.steps[i].is_target) {
					*s = one.steps[i];
				}
			}
			s->item = it;
			copy(s->component, sizeof(s->component), dxr_item_legacy_name(it));
			copy(s->id, sizeof(s->id), id);
			copy(s->label, sizeof(s->label), dxr_item_label(it));
			s->state = DXR_ST_NOT_FETCHABLE;
			s->needed = false;
			s->is_target = true;
			s->left_for_acceptance = true;
			s->reason[0] = '\0';
			for (int i = 0; i < one.n_prereqs; i++) {
				if (one.prereqs[i].needs_acceptance) {
					char note[200];
					(void)snprintf(note, sizeof(note), "needs acceptance of %s's licence",
					               one.prereqs[i].name);
					append_reason(s, note);
					if (n_pending < DXR_MAX_PREREQS) {
						pending[n_pending++] = one.prereqs[i];
					}
				}
			}
			append_reason(s, whys[n]);
			n_for_acceptance++;
			continue;
		}
		if (one.gate != DXR_GET_OK) {
			struct dxr_step *s = &skipped[n_skipped++];
			memset(s, 0, sizeof(*s));
			s->hash_match = -1;
			for (int i = 0; i < one.n; i++) {
				if (one.steps[i].is_target) {
					*s = one.steps[i];
				}
			}
			s->item = it;
			copy(s->component, sizeof(s->component), dxr_item_legacy_name(it));
			copy(s->id, sizeof(s->id), id);
			copy(s->label, sizeof(s->label), dxr_item_label(it));
			s->state = one.gate == DXR_GET_INCOMPATIBLE ? DXR_ST_INCOMPATIBLE : DXR_ST_NOT_FETCHABLE;
			s->needed = false;
			s->is_target = true;
			copy(s->reason, sizeof(s->reason), one.gate_reason);
			append_reason(s, whys[n]);
			continue;
		}
		targets[n] = it;
		why_ptrs[n] = whys[n];
		n++;
	}
	build_plan(c, env, "(default)", targets, why_ptrs, n, NULL, DXR_PLAN_INSTALL, opts, p);
	for (int i = 0; i < n_skipped && p->n < DXR_MAX_STEPS; i++) {
		p->steps[p->n++] = skipped[i];
	}
	for (int i = 0; i < n_pending && p->n_prereqs < DXR_MAX_PREREQS; i++) {
		p->prereqs[p->n_prereqs++] = pending[i];
	}
	p->skipped_for_acceptance += n_for_acceptance;
	cache_and_totals(env, p);
}

static const char *const k_prereq_actions[] = {"none", "install", "update", "keep"};

//! A prerequisite row's licence fields: `terms_url` and, with it, what accepting it takes.
static void
add_terms_json(cJSON *x, const struct dxr_prereq *q)
{
	if (q->terms_url[0] == '\0') {
		return;
	}
	cJSON_AddStringToObject(x, "terms_url", q->terms_url);
	if (q->terms_sha256[0] != '\0') {
		cJSON_AddStringToObject(x, "terms_sha256", q->terms_sha256);
	}
	if (q->terms_size > 0) {
		cJSON_AddNumberToObject(x, "terms_size", q->terms_size);
	}
	cJSON_AddBoolToObject(x, "terms_accepted", q->terms_accepted);
	cJSON_AddBoolToObject(x, "needs_acceptance", q->needs_acceptance);
}

/*!
 * A prerequisite row's `update`, present only when there is one to offer:
 * both builds, its size, and what an earlier update left behind. `action`
 * stays "none" until the plan installs it.
 */
static void
add_update_json(cJSON *x, const struct dxr_prereq *q)
{
	if (!q->updatable) {
		return;
	}
	cJSON *u = cJSON_AddObjectToObject(x, "update");
	cJSON_AddStringToObject(u, "installed", q->offer.installed_label);
	cJSON_AddStringToObject(u, "available", q->offer.build_label);
	cJSON_AddStringToObject(u, "installed_build", q->offer.installed);
	cJSON_AddStringToObject(u, "available_build", q->offer.build);
	cJSON_AddBoolToObject(u, "incomplete", q->offer.incomplete);
	cJSON_AddNumberToObject(u, "size", q->update_size);
	cJSON_AddNumberToObject(u, "download", q->update_download);
	cJSON_AddBoolToObject(u, "needs_acceptance", !q->terms_accepted);
}

static const char *
action_of(const struct dxr_step *s)
{
	if (s->state == DXR_ST_MISSING) {
		return "install";
	}
	if (s->state == DXR_ST_TOO_OLD) {
		return s->rebuild ? "reinstall" : "upgrade";
	}
	return s->state == DXR_ST_OK ? "none" : "skip";
}

char *
dxr_plan_json(const struct dxr_plan *p)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "for", p->for_name ? p->for_name : "");
	cJSON_AddNumberToObject(o, "schema", p->schema);
	cJSON_AddNumberToObject(o, "gate", p->gate);
	if (p->gate_reason[0]) {
		cJSON_AddStringToObject(o, "gate_reason", p->gate_reason);
	}
	cJSON_AddNumberToObject(o, "total_size", p->total_size);
	cJSON_AddNumberToObject(o, "total_download", p->total_download);
	cJSON_AddBoolToObject(o, "needs_acceptance", p->needs_acceptance > 0 || p->skipped_for_acceptance > 0);
	// `install <id>` of a current item that only installs a missing prerequisite.
	cJSON_AddBoolToObject(o, "prerequisites_only", p->prerequisites_only);
	// The items left out of this plan, not needed by the caller but detected or
	// recommended, because a prerequisite's licence is not accepted: the plan
	// still succeeds without them (exit 0 from `ensure-for`), so a caller that
	// wants to offer them reads this list (dxr-get.md § Third-party licence acceptance).
	cJSON *left = cJSON_AddArrayToObject(o, "left_out_for_acceptance");
	for (int i = 0; i < p->n; i++) {
		if (p->steps[i].left_for_acceptance && p->steps[i].id[0] != '\0') {
			cJSON_AddItemToArray(left, cJSON_CreateString(p->steps[i].id));
		}
	}
	/*
	 * One FLAT object per action, `component` first: deployed installers scan
	 * this with a string search from `"component":"` to the first `}` and
	 * read `state`, `target` and `size` from that span (the DisplayXR Browser
	 * installer's PlanSummary). Never nest an object or an array in here.
	 */
	cJSON *arr = cJSON_AddArrayToObject(o, "actions");
	for (int i = 0; i < p->n; i++) {
		const struct dxr_step *s = &p->steps[i];
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "component", s->component);
		if (s->installed[0]) {
			cJSON_AddStringToObject(x, "installed", s->installed);
		} else {
			cJSON_AddNullToObject(x, "installed");
		}
		cJSON_AddStringToObject(x, "state", k_state_names[s->state]);
		if (s->required[0]) {
			cJSON_AddStringToObject(x, "required", s->required);
		}
		if (s->target) {
			cJSON_AddStringToObject(x, "target", s->target);
		}
		cJSON_AddNumberToObject(x, "size", s->size);
		if (s->reason[0]) {
			cJSON_AddStringToObject(x, "reason", s->reason);
		}
		// Schema-2 additions, after the schema-1 fields.
		cJSON_AddStringToObject(x, "id", s->id);
		cJSON_AddStringToObject(x, "kind", s->kind == DXR_STEP_EXTERNAL ? "external" : "item");
		cJSON_AddStringToObject(x, "action", action_of(s));
		cJSON_AddBoolToObject(x, "current", s->current);
		if (s->hash_match >= 0) {
			cJSON_AddBoolToObject(x, "hash_match", s->hash_match == 1);
		}
		cJSON_AddNumberToObject(x, "download", dxr_step_needs_work(s) ? s->download : 0);
		cJSON_AddItemToArray(arr, x);
	}
	cJSON *pre = cJSON_AddArrayToObject(o, "prerequisites");
	for (int i = 0; i < p->n_prereqs; i++) {
		const struct dxr_prereq *q = &p->prereqs[i];
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "name", q->name);
		cJSON_AddStringToObject(x, "for", q->for_id);
		cJSON_AddBoolToObject(x, "met", q->met);
		cJSON_AddBoolToObject(x, "installable", q->installable);
		cJSON_AddBoolToObject(x, "replaceable", q->replaceable);
		cJSON_AddStringToObject(x, "action", k_prereq_actions[q->action]);
		if (q->notice[0]) {
			cJSON_AddStringToObject(x, "notice", q->notice);
		}
		if (q->info_url[0]) {
			cJSON_AddStringToObject(x, "info_url", q->info_url);
		}
		add_update_json(x, q);
		add_terms_json(x, q);
		cJSON_AddItemToArray(pre, x);
	}
	char *s = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	return s;
}

void
dxr_plan_text(const struct dxr_plan *p, FILE *out)
{
	double cached = p->total_size - p->total_download;
	for (int i = 0; i < p->n; i++) {
		const struct dxr_step *s = &p->steps[i];
		if (s->state == DXR_ST_MISSING) {
			(void)fprintf(out, "%s: not installed -> install %s (%.1f MB)\n", s->label, s->target,
			              s->size / 1048576.0);
		} else if (s->state == DXR_ST_TOO_OLD && s->replace) {
			(void)fprintf(out, "%s: %s is an edition the catalog replaces -> update to %s (%.1f MB)\n",
			              s->label, s->installed, s->target, s->size / 1048576.0);
		} else if (s->state == DXR_ST_TOO_OLD && s->update) {
			(void)fprintf(out, "%s: %s -> update to %s (%.1f MB)\n", s->label, s->installed, s->target,
			              s->size / 1048576.0);
		} else if (s->state == DXR_ST_TOO_OLD && s->rebuild) {
			(void)fprintf(out, "%s: %s is a different build -> reinstall %s (%.1f MB)\n", s->label,
			              s->installed, s->target, s->size / 1048576.0);
		} else if (s->state == DXR_ST_TOO_OLD) {
			(void)fprintf(out, "%s: %s is too old -> update to %s (%.1f MB)\n", s->label, s->installed,
			              s->target, s->size / 1048576.0);
		} else if (s->state == DXR_ST_NOT_FETCHABLE) {
			(void)fprintf(out, "%s: %s, but %s\n", s->label, s->installed[0] ? "too old" : "not installed",
			              s->reason);
		} else if (s->state == DXR_ST_INCOMPATIBLE) {
			(void)fprintf(out, "%s: not compatible -> skipped. %s\n", s->label, s->reason);
		} else if (s->current) {
			(void)fprintf(out, "%s: %s is installed and is the catalog's version -> not downloaded\n",
			              s->label, s->installed);
		} else {
			(void)fprintf(out, "%s: %s is installed and satisfies the requirement -> not downloaded\n",
			              s->label, s->installed);
		}
	}
	for (int i = 0; i < p->n_prereqs; i++) {
		const struct dxr_prereq *q = &p->prereqs[i];
		if (q->action == DXR_PRE_UPDATE && q->notice[0]) {
			(void)fprintf(out, "Before %s is updated: %s\n", q->name, q->notice);
		}
		if ((q->action == DXR_PRE_INSTALL || q->action == DXR_PRE_UPDATE) && q->terms_url[0]) {
			if (q->needs_acceptance) {
				char req[300];
				terms_requires(req, sizeof(req), q->for_id, q->name);
				(void)fprintf(out,
				              "%s: %s\n"
				              "  Read it with: dxr-get terms \"%s\" (it prints the text, then the\n"
				              "  --accept-license value that accepts exactly that text)\n",
				              req, q->terms_url, q->name);
			} else {
				(void)fprintf(out, "%s: its licence is accepted (%s)\n", q->name, q->terms_url);
			}
		}
		if (q->action == DXR_PRE_KEEP) {
			(void)fprintf(
			    out,
			    "Prerequisite present: %s (an edition the catalog would replace; kept as it is by "
			    "this machine's setting)\n",
			    q->name);
		} else if (q->met) {
			(void)fprintf(out, "Prerequisite present: %s\n", q->name);
			if (q->updatable && q->action == DXR_PRE_NONE) {
				(void)fprintf(out,
				              "  %s: %s is installed, the catalog has %s (not updated unless asked: "
				              "--update-prerequisites)\n",
				              q->offer.incomplete ? "its last update did not finish"
				                                  : "update available",
				              q->offer.installed_label, q->offer.build_label);
			}
		} else if (!q->installable) {
			(void)fprintf(out,
			              "Prerequisite MISSING: %s (needed by %s). DisplayXR does not install it%s%s\n",
			              q->name, q->for_id, q->info_url[0] ? "; get it from " : "", q->info_url);
		}
	}
	if (p->gate == DXR_GET_INCOMPATIBLE) {
		(void)fprintf(out, "Not compatible: %s\n", p->gate_reason);
	}
	if (p->todo == 0) {
		(void)fprintf(out, "Nothing to install.\n");
	} else {
		(void)fprintf(out, "Total download: %.1f MB\n", p->total_size / 1048576.0);
		if (cached > 0) {
			(void)fprintf(out, "Already downloaded: %.1f MB, still to fetch: %.1f MB\n", cached / 1048576.0,
			              p->total_download / 1048576.0);
		}
	}
	(void)fflush(out);
}

/*
 * Inventory.
 */

cJSON *
dxr_list_catalog(const struct dxr_catalog *c, const struct dxr_env *env, bool outdated_only, bool fixed_runtime)
{
	static struct dxr_plan plan;
	// As `install <id>` plans it: a current item's MISSING prerequisite is installed too
	// (prereqs_of_current), so its row says so (action "install") and a front end can offer it.
	const struct dxr_plan_opts opts = {.no_runtime = fixed_runtime, .prereqs_of_current = true};
	cJSON *arr = cJSON_CreateArray();
	const cJSON *it;
	cJSON_ArrayForEach(it, c->items)
	{
		const char *id = dxr_item_id(it);
		if (id == NULL || dxr_item_find(c, id) != it) {
			continue;
		}
		const cJSON *asset = dxr_item_asset(it);
		const char *target = jstr(asset, "version");
		char installed[64];
		const bool have = dxr_installed_version(env, it, installed, sizeof(installed));
		struct dxr_receipt rc;
		const bool receipt = env->receipt != NULL && env->receipt(env->user, id, &rc);
		const char *sha = jstr(asset, "sha256");
		const char *state = "not_installed";
		if (have && target != NULL) {
			int cmp = dxr_vercmp(installed, target);
			state = cmp < 0 ? "outdated" : (cmp > 0 ? "newer" : "current");
			if (cmp == 0 && receipt && sha != NULL && rc.sha256[0] != '\0' &&
			    dxr_vercmp(rc.version, installed) == 0 && strcmp(rc.sha256, sha) != 0) {
				state = "rebuilt"; // same version, another build than the one installed
			}
		} else if (have) {
			state = "installed";
		}
		if (outdated_only && strcmp(state, "outdated") != 0 && strcmp(state, "rebuilt") != 0) {
			continue;
		}
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "id", id);
		cJSON_AddStringToObject(x, "name", dxr_item_label(it));
		cJSON_AddStringToObject(x, "class", dxr_item_class(it));
		if (jstr(it, "registered_id")) {
			cJSON_AddStringToObject(x, "registered_id", jstr(it, "registered_id"));
		}
		cJSON_AddStringToObject(x, "publisher", jstr(it, "publisher") ? jstr(it, "publisher") : "");
		cJSON_AddStringToObject(x, "tier", jstr(it, "tier") ? jstr(it, "tier") : "listed");
		if (have) {
			cJSON_AddStringToObject(x, "installed", installed);
		} else {
			cJSON_AddNullToObject(x, "installed");
		}
		if (target != NULL) {
			cJSON_AddStringToObject(x, "available", target);
		} else {
			cJSON_AddNullToObject(x, "available");
		}
		cJSON_AddStringToObject(x, "state", state);
		cJSON_AddBoolToObject(x, "installable", asset != NULL);
		cJSON_AddBoolToObject(x, "receipt", receipt);
		// Whether `uninstall <id>` has a command to run: the receipt recorded one. A receipt
		// without one (every schema-1 install) is refused with exit 43, so a front end must
		// not offer the removal.
		cJSON_AddBoolToObject(x, "can_uninstall", receipt && rc.uninstall[0] != '\0');
		const char *listing = jstr(jobj(platform_asset(it), "listing"), "url");
		if (listing == NULL) {
			listing = jstr(jobj(it, "links"), "listing");
		}
		if (listing != NULL) {
			cJSON_AddStringToObject(x, "listing", listing);
		}

		// What a setup page needs beyond the state, so one call answers it.
		if (jstr(it, "summary")) {
			cJSON_AddStringToObject(x, "summary", jstr(it, "summary"));
		}
		const cJSON *aliases = jarr(it, "aliases");
		cJSON_AddItemToObject(x, "aliases", aliases ? cJSON_Duplicate(aliases, 1) : cJSON_CreateArray());
		// §5.6.6: a research item is never pre-ticked: not recommended, never
		// "detected", and it carries the badge a setup page shows.
		const bool research = dxr_item_research(it);
		cJSON_AddBoolToObject(x, "recommended",
		                      !research && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(it, "recommended")));
		cJSON_AddBoolToObject(x, "research", research);
		if (research) {
			cJSON_AddStringToObject(x, "badge", DXR_RESEARCH_BADGE);
		}
		char why[256];
		why[0] = '\0';
		const bool high = !research && dxr_detect_item(c, it, env, true, why, sizeof(why));
		const bool any = high || (!research && dxr_detect_item(c, it, env, false, why, sizeof(why)));
		cJSON_AddStringToObject(x, "detected", high ? "high" : (any ? "low" : "none"));
		if (any) {
			cJSON_AddStringToObject(x, "evidence", why);
		}
		const cJSON *sz = asset ? cJSON_GetObjectItemCaseSensitive(asset, "size") : NULL;
		cJSON_AddNumberToObject(x, "size", cJSON_IsNumber(sz) ? sz->valuedouble : 0);

		// `install <id>` is the question: what would it fetch for this item, is
		// the item compatible with the runtime, what does it need from outside.
		// The runtime item is the yardstick, not a thing to judge against itself.
		// `download` deducts the download cache; `install_size` does not: the bytes of
		// every installer `install <id>` would run for this item. A front end needs both,
		// because `download` 0 means "nothing to fetch", not "nothing to install" -- with
		// everything cached it is 0 while a prerequisite's installer still runs.
		double download = 0, install_size = 0;
		bool compatible = true;
		cJSON *pre = cJSON_CreateArray();
		const char *cls = dxr_item_class(it);
		if (cls != NULL && strcmp(cls, "runtime") == 0) {
			if (asset != NULL && (strcmp(state, "not_installed") == 0 || strcmp(state, "outdated") == 0 ||
			                      strcmp(state, "rebuilt") == 0)) {
				download = cJSON_IsNumber(sz) ? sz->valuedouble : 0;
				install_size = download;
				if (env->cached_bytes != NULL && sha != NULL && jstr(asset, "file") != NULL) {
					double got = (double)env->cached_bytes(env->user, sha, jstr(asset, "file"),
					                                       (uint64_t)download);
					download = got >= download ? 0 : download - got;
				}
			}
		} else {
			dxr_make_plan(c, env, id, NULL, DXR_PLAN_INSTALL, &opts, &plan);
			compatible = plan.gate != DXR_GET_INCOMPATIBLE;
			for (int i = 0; i < plan.n; i++) {
				// The item's own asset and its external prerequisites' assets;
				// not the runtime or other items, which have rows of their own.
				if (plan.steps[i].item == it && dxr_step_needs_work(&plan.steps[i])) {
					download += plan.steps[i].download;
					install_size += plan.steps[i].size;
				}
			}
			for (int i = 0; i < plan.n_prereqs; i++) {
				const struct dxr_prereq *q = &plan.prereqs[i];
				if (strcmp(q->for_id, id) != 0) {
					continue;
				}
				cJSON *e = cJSON_CreateObject();
				cJSON_AddStringToObject(e, "name", q->name);
				cJSON_AddBoolToObject(e, "met", q->met);
				cJSON_AddBoolToObject(e, "installable", q->installable);
				cJSON_AddBoolToObject(e, "replaceable", q->replaceable);
				cJSON_AddStringToObject(e, "action", k_prereq_actions[q->action]);
				if (q->notice[0]) {
					cJSON_AddStringToObject(e, "notice", q->notice);
				}
				if (q->info_url[0]) {
					cJSON_AddStringToObject(e, "info_url", q->info_url);
				}
				if (q->has_vendor_setup) {
					const struct dxr_vendor_setup *v = &q->vendor_setup;
					cJSON *j = cJSON_AddObjectToObject(e, "vendor_setup");
					cJSON_AddStringToObject(j, "id", v->rule->id);
					cJSON_AddStringToObject(j, "vendor", v->rule->vendor);
					cJSON_AddStringToObject(j, "version", v->version);
					cJSON_AddNumberToObject(j, "size", (double)v->size);
					if (v->after[0]) {
						cJSON_AddStringToObject(j, "after", v->after);
					}
				}
				add_update_json(e, q);
				add_terms_json(e, q);
				cJSON_AddItemToArray(pre, e);
			}
		}
		cJSON_AddNumberToObject(x, "download", compatible ? download : 0);
		cJSON_AddNumberToObject(x, "install_size", compatible ? install_size : 0);
		cJSON_AddBoolToObject(x, "compatible", compatible);
		if (!compatible) {
			cJSON_AddStringToObject(x, "incompatible_reason", plan.gate_reason);
		}
		cJSON_AddItemToObject(x, "prerequisites", pre);
		cJSON_AddItemToArray(arr, x);
	}
	return arr;
}

cJSON *
dxr_list_receipts(const struct dxr_env *env, const struct dxr_receipt *r, int n)
{
	cJSON *arr = cJSON_CreateArray();
	for (int i = 0; i < n; i++) {
		cJSON *x = cJSON_CreateObject();
		cJSON_AddStringToObject(x, "id", r[i].id);
		cJSON_AddStringToObject(x, "name", r[i].name[0] ? r[i].name : r[i].id);
		cJSON_AddStringToObject(x, "class", r[i].item_class);
		cJSON_AddStringToObject(x, "publisher", r[i].publisher);
		cJSON_AddStringToObject(x, "version", r[i].version);
		// What is on the machine NOW, read from where the receipt says the component
		// keeps its version: a receipt outlives a component removed by its own
		// uninstaller. null = the value is gone; no field = the receipt does not
		// say where to look (or there is no machine to ask), so nothing was checked.
		const bool dpkg = strncmp(r[i].version_path, DXR_DPKG_SOURCE, strlen(DXR_DPKG_SOURCE)) == 0;
		if (env != NULL && (dpkg ? env->pkg_version != NULL : env->reg_sz != NULL) &&
		    r[i].version_path[0] != '\0') {
			char now[64];
			if (dxr_version_read(env, r[i].version_path, now, sizeof(now))) {
				cJSON_AddStringToObject(x, "installed", now);
			} else {
				cJSON_AddNullToObject(x, "installed");
			}
		}
		cJSON_AddStringToObject(x, "source_url", r[i].source_url);
		cJSON_AddStringToObject(x, "sha256", r[i].sha256);
		cJSON_AddStringToObject(x, "install_time", r[i].install_time);
		cJSON_AddBoolToObject(x, "can_uninstall", r[i].uninstall[0] != '\0');
		cJSON_AddStringToObject(x, "uninstall_command", r[i].uninstall);
		cJSON_AddItemToArray(arr, x);
	}
	return arr;
}

int
dxr_uninstall_check(const struct dxr_receipt *r,
                    const struct dxr_receipt *all,
                    int n,
                    bool elevated,
                    const char **result,
                    char *detail,
                    size_t detail_size)
{
	char deps[400];
	detail[0] = '\0';
	// What elevation cannot fix comes first: a caller told "needs elevation"
	// would elevate, run again, and only then learn it could never work.
	if (r == NULL) {
		*result = "not_installed";
		if (dxr_platform_is_windows()) {
			copy(detail, detail_size,
			     "dxr-get has no install receipt for this id (see `dxr-get list --installed`). A component "
			     "that was installed by its own installer or by the bundle is removed from Windows "
			     "Settings > "
			     "Apps > Installed apps");
		} else {
			copy(detail, detail_size,
			     "dxr-get has no install receipt for this id (see `dxr-get list --installed`). A package "
			     "that was installed some other way is removed with the system's package manager "
			     "(apt remove <package>)");
		}
		return DXR_GET_NOT_INSTALLED;
	}
	if (r->uninstall[0] == '\0') {
		*result = "no_uninstall_command";
		(void)snprintf(
		    detail, detail_size,
		    "%s was installed from a catalog entry that names no uninstall command, so dxr-get cannot "
		    "remove it. That is the case for every item of the schema-1 catalog, and for a schema-2 "
		    "item without an `uninstall` rule. Remove it from %s. Nothing was changed",
		    r->name[0] ? r->name : r->id,
		    dxr_platform_is_windows() ? "Windows Settings > Apps > Installed apps (or run its own uninstaller)"
		                              : "the system's package manager (apt remove <package>)");
		return DXR_GET_CANNOT_UNINSTALL;
	}
	if (dxr_receipt_dependents(all, n, r->id, deps, sizeof(deps)) > 0) {
		*result = "required_by_others";
		(void)snprintf(detail, detail_size, "still required by: %s. Uninstall those first", deps);
		return DXR_GET_CANNOT_UNINSTALL;
	}
	if (!elevated) {
		*result = "needs_elevation";
		copy(detail, detail_size, "uninstalling needs an elevated process");
		return DXR_GET_NEEDS_ADMIN;
	}
	*result = "ok";
	return DXR_GET_OK;
}

int
dxr_receipt_dependents(const struct dxr_receipt *all, int n, const char *id, char *out, size_t out_size)
{
	int count = 0;
	out[0] = '\0';
	const size_t idl = strlen(id);
	for (int i = 0; i < n; i++) {
		if (strcmp(all[i].id, id) == 0) {
			continue;
		}
		for (const char *p = all[i].requires_ids; *p != '\0';) {
			const char *e = strchr(p, ',');
			size_t l = e ? (size_t)(e - p) : strlen(p);
			if (l == idl && strncmp(p, id, l) == 0) {
				size_t ol = strlen(out);
				(void)snprintf(out + ol, out_size - ol, "%s%s", ol ? ", " : "", all[i].id);
				count++;
				break;
			}
			p += l + (e ? 1 : 0);
		}
	}
	return count;
}

/*
 * Several items in one `install` / `uninstall`.
 */

enum dxr_install_verdict
dxr_install_judge(const struct dxr_plan *p, bool elevated)
{
	if (p->gate == DXR_GET_INCOMPATIBLE) {
		return DXR_INSTALL_INCOMPATIBLE;
	}
	if (p->todo == 0 && p->gate == DXR_GET_OK) {
		return DXR_INSTALL_NOTHING;
	}
	if (p->needs_acceptance > 0) {
		return DXR_INSTALL_NEEDS_ACCEPTANCE;
	}
	if (!elevated) {
		return DXR_INSTALL_NEEDS_ADMIN;
	}
	if (p->gate == DXR_GET_NOT_FETCHABLE) {
		return DXR_INSTALL_NOT_FETCHABLE;
	}
	return p->prerequisites_only ? DXR_INSTALL_PREREQS_ONLY : DXR_INSTALL_PROCEED;
}

const char *
dxr_install_result_word(enum dxr_install_verdict v, int code)
{
	switch (v) {
	case DXR_INSTALL_NOTHING: return "nothing_to_do";
	case DXR_INSTALL_PREREQS_ONLY:
		return code == DXR_GET_OK                   ? "prerequisite_installed"
		       : code == DXR_GET_TERMS_NOT_RECORDED ? "prerequisite_installed_unrecorded"
		                                            : "failed";
	case DXR_INSTALL_INCOMPATIBLE: return "incompatible";
	case DXR_INSTALL_NEEDS_ACCEPTANCE: return "needs_acceptance";
	case DXR_INSTALL_NEEDS_ADMIN: return "needs_elevation";
	case DXR_INSTALL_NOT_FETCHABLE: return "not_fetchable";
	default:
		return code == DXR_GET_OK                   ? "installed"
		       : code == DXR_GET_TERMS_NOT_RECORDED ? "installed_unrecorded"
		                                            : "failed";
	}
}

cJSON *
dxr_install_item_json(const char *id, int code, const char *result, const char *plan_json)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", id);
	cJSON_AddNumberToObject(o, "exit", code);
	cJSON_AddStringToObject(o, "result", result);
	cJSON *plan = plan_json != NULL ? cJSON_Parse(plan_json) : NULL;
	if (plan != NULL) {
		cJSON_AddItemToObject(o, "plan", plan);
	}
	return o;
}

cJSON *
dxr_multi_json(cJSON *items, int *out_exit)
{
	int first = DXR_GET_OK;
	const cJSON *x;
	cJSON_ArrayForEach(x, items)
	{
		const cJSON *e = cJSON_GetObjectItemCaseSensitive(x, "exit");
		if (first == DXR_GET_OK && cJSON_IsNumber(e) && e->valueint != DXR_GET_OK) {
			first = e->valueint;
		}
	}
	cJSON *o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "exit", first);
	cJSON_AddItemToObject(o, "items", items);
	if (out_exit != NULL) {
		*out_exit = first;
	}
	return o;
}

/*
 * Text from the command line or the environment.
 */

bool
dxr_arg_ok(const char *arg)
{
	if (arg == NULL) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)arg; *p != '\0'; p++) {
		if (*p < 0x20 || *p == 0x7F) {
			return false;
		}
	}
	return true;
}

void
dxr_log_sanitize(char *text)
{
	for (unsigned char *p = (unsigned char *)text; *p != '\0'; p++) {
		if ((*p < 0x20 && *p != '\n' && *p != '\t') || *p == 0x7F) {
			*p = '?';
		}
	}
}

bool
dxr_dev_switches_resolve(bool test_build,
                         bool arg_no_verify,
                         bool env_dev,
                         bool env_allow_unsigned,
                         struct dxr_dev_switches *out,
                         char *why,
                         size_t why_size,
                         char *ignored,
                         size_t ignored_size)
{
	out->no_verify_catalog = false;
	out->allow_unsigned = false;
	if (why_size > 0) {
		why[0] = '\0';
	}
	if (ignored != NULL && ignored_size > 0) {
		ignored[0] = '\0';
	}
	if (!test_build) {
		if (arg_no_verify) {
			(void)snprintf(why, why_size,
			               "--no-verify-catalog exists only in a test-root-key build of dxr-get "
			               "(CMake DXR_GET_TEST_ROOT_KEY); this build always verifies the catalog");
			return false;
		}
		if (ignored != NULL && (env_dev || env_allow_unsigned)) {
			(void)snprintf(ignored, ignored_size,
			               "%s%s%s ignored: honoured only by a test-root-key build of dxr-get",
			               env_dev ? "DXR_GET_DEV" : "", env_dev && env_allow_unsigned ? " and " : "",
			               env_allow_unsigned ? "DXR_GET_ALLOW_UNSIGNED" : "");
		}
		return true;
	}
	if (arg_no_verify && !env_dev) {
		(void)snprintf(why, why_size, "--no-verify-catalog needs DXR_GET_DEV=1");
		return false;
	}
	out->no_verify_catalog = arg_no_verify;
	out->allow_unsigned = env_allow_unsigned;
	return true;
}

/*
 * The POSIX receipt and uninstall rule.
 */

static const struct
{
	const char *key;
	size_t off;
	size_t size;
} k_receipt_fields[] = {
#define RF(k, f) {k, offsetof(struct dxr_receipt, f), sizeof(((struct dxr_receipt *)0)->f)}
    RF("Name", name),
    RF("Class", item_class),
    RF("Publisher", publisher),
    RF("Version", version),
    RF("SourceUrl", source_url),
    RF("Sha256", sha256),
    RF("File", file),
    RF("InstallTime", install_time),
    RF("UninstallCommand", uninstall),
    RF("VersionPath", version_path),
    RF("Requires", requires_ids),
#undef RF
};

char *
dxr_receipt_to_json(const struct dxr_receipt *r)
{
	cJSON *o = cJSON_CreateObject();
	for (size_t i = 0; i < ARRAY_SIZE(k_receipt_fields); i++) {
		cJSON_AddStringToObject(o, k_receipt_fields[i].key, (const char *)r + k_receipt_fields[i].off);
	}
	char *s = cJSON_Print(o);
	cJSON_Delete(o);
	return s;
}

bool
dxr_receipt_from_json(const char *text, size_t len, const char *id, struct dxr_receipt *r)
{
	memset(r, 0, sizeof(*r));
	cJSON *o = text != NULL ? cJSON_ParseWithLength(text, len) : NULL;
	if (!cJSON_IsObject(o) || id == NULL) {
		cJSON_Delete(o);
		return false;
	}
	copy(r->id, sizeof(r->id), id);
	for (size_t i = 0; i < ARRAY_SIZE(k_receipt_fields); i++) {
		const char *v = jstr(o, k_receipt_fields[i].key);
		copy((char *)r + k_receipt_fields[i].off, k_receipt_fields[i].size, v);
	}
	cJSON_Delete(o);
	return r->version[0] != '\0';
}

#define APT_REMOVE "apt-get remove -y "

bool
dxr_package_uninstall_command(const cJSON *asset, char *out, size_t out_size)
{
	out[0] = '\0';
	const cJSON *un = jobj(asset, "uninstall");
	const char *kind = jstr(un, "kind"), *name = jstr(un, "name");
	const char *installed = jstr(jobj(asset, "installed"), "package");
	// It removes exactly the package the asset installs (dxr_deb_asset_rules).
	if (kind == NULL || strcmp(kind, "package") != 0 || !dxr_deb_package_ok(name) || installed == NULL ||
	    strcmp(installed, name) != 0) {
		return false;
	}
	(void)snprintf(out, out_size, APT_REMOVE "%s", name);
	return true;
}

bool
dxr_package_of_uninstall_command(const char *command, char *package, size_t package_size)
{
	package[0] = '\0';
	const size_t pl = strlen(APT_REMOVE);
	if (command == NULL || strncmp(command, APT_REMOVE, pl) != 0 || !dxr_deb_package_ok(command + pl)) {
		return false;
	}
	copy(package, package_size, command + pl);
	return true;
}
