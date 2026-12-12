// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A stand-in for `dxr-get`, driven by tests_cli_catalog.
 *
 * It speaks the engine's command line and exit codes (dxr-get.md) with canned
 * answers, so `displayxr-cli catalog`'s argument mapping, exit-code mapping,
 * JSON envelope and elevation step are tested on every platform without a
 * catalog, a network or an installer.
 *
 *   FAKE_DXR_GET_LOG=<file>   every invocation appends its arguments, joined by '|'
 *   FAKE_DXR_GET_ADMIN=1      answer as an elevated process would
 *
 * What it does is chosen by the item id and by the `--catalog` value:
 *   --catalog offline   exit 10 with the offline document
 *   --catalog garbage   `list` prints text that is not JSON, exit 0
 *   --catalog slow      sleeps 5 s before answering (the bounded-wait test)
 *   --catalog current   `outdated` reports nothing
 *   --catalog garbage   `install` / `uninstall` also print text that is not JSON, exit 0
 *   --catalog flood     a several-item run sends ~600 KB of messages around its result lines
 *   --catalog mute      a several-item run sends no `result:` line at all
 *   install open-conv | leia-sr | --default   a plan with work: 50 when not elevated, else 0
 *   install browser     nothing to do, 0
 *   install nofetch     gate 40: 50 when not elevated (the engine's order), else 40
 *   install incompat    41
 *   install badsig | dlfail | verify | child   11 | 20 | 21 | 30
 *   uninstall leia-sr | open-conv   50 when not elevated, else 0
 *   uninstall browser   43;   uninstall <other>   42
 *   install licensed    its prerequisite "Fixture runtime" names a licence: 44 unless
 *                       --accept-license "Fixture runtime=<FAKE_TERMS_SHA>", then like open-conv
 *   install unrecorded  installs (elevated), exit 45: the acceptance was not recorded
 *   install licensed-current   the item is current; only its missing prerequisite
 *                       "Fixture runtime" runs (`prerequisites_only`): 44 / accepted like licensed
 *   terms <name> --json the fixture licence text of "Fixture runtime" (verified); with
 *                       --catalog revised, a text of ANOTHER hash (a revised licence)
 *
 * Fixture licence data only: never a real licence text or its hash.
 *
 * Like the engine: one item answers with the single-item document; several
 * answer `{"exit","items":[...]}`, each item judged alone, exit = the first
 * failure, and a `result: <id>: <code> <word>` message per item.
 * `--log-pipe <token>` sends every message to the front end's pipe, through
 * the code dxr-get itself uses (get_log_channel.h). There is no `--log
 * <file>`: like the engine, it takes no path to write to (exit 2).
 */

#include "get_log_channel.h"


#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define nap_ms(ms) Sleep(ms)
#else
#include <unistd.h>
#define nap_ms(ms) usleep((ms)*1000)
#endif

#define MAX_IDS 32

#define ROW_RUNTIME                                                                                                    \
	"{\"id\":\"runtime\",\"name\":\"DisplayXR Runtime\",\"class\":\"runtime\",\"publisher\":\"displayxr\","        \
	"\"tier\":\"verified\",\"installed\":\"2.60.0\",\"available\":\"2.70.0\",\"state\":\"outdated\","              \
	"\"installable\":true,\"receipt\":false,\"aliases\":[\"runtime\"],\"recommended\":false,"                      \
	"\"detected\":\"none\",\"size\":50000000,\"download\":50000000,\"compatible\":true,\"prerequisites\":[]}"
#define ROW_LEIA                                                                                                       \
	"{\"id\":\"leia-sr\",\"name\":\"Leia SR display processor\",\"class\":\"display_processor\","                  \
	"\"registered_id\":\"leia-sr\",\"publisher\":\"leia\",\"tier\":\"verified\",\"installed\":\"2.22.0\","         \
	"\"available\":\"2.23.0\",\"state\":\"outdated\",\"installable\":true,\"receipt\":true,"                       \
	"\"summary\":\"Weaving for Leia panels\",\"aliases\":[\"leia_plugin\"],\"recommended\":false,"                 \
	"\"detected\":\"high\",\"evidence\":\"display EDID 44048/16711\",\"size\":31457280,\"download\":31457280,"     \
	"\"compatible\":true,\"prerequisites\":[{\"name\":\"SR Platform\",\"met\":true,\"installable\":false}]}"
#define ROW_CONV                                                                                                       \
	"{\"id\":\"open-conv\",\"name\":\"Open conversion provider\",\"class\":\"conversion_provider\","               \
	"\"registered_id\":\"open-conv\",\"publisher\":\"displayxr\",\"tier\":\"verified\",\"installed\":null,"        \
	"\"available\":\"0.5.0\",\"state\":\"not_installed\",\"installable\":true,\"receipt\":false,"                  \
	"\"aliases\":[],\"recommended\":true,\"detected\":\"none\",\"size\":1000,\"download\":1000,"                   \
	"\"compatible\":true,\"prerequisites\":[]}"
#define ROW_BROWSER                                                                                                    \
	"{\"id\":\"browser\",\"name\":\"DisplayXR Browser\",\"class\":\"app\",\"publisher\":\"displayxr\","            \
	"\"tier\":\"verified\",\"installed\":\"1.10.5\",\"available\":\"1.10.5\",\"state\":\"current\","               \
	"\"installable\":true,\"receipt\":true,\"aliases\":[\"browser\"],\"recommended\":false,"                       \
	"\"detected\":\"none\",\"size\":200,\"download\":0,\"compatible\":true,\"prerequisites\":[]}"
#define ROW_LINKOUT                                                                                                    \
	"{\"id\":\"vendor.hands\",\"name\":\"Vendor hands\",\"class\":\"input_provider\","                             \
	"\"registered_id\":\"vendor-hands\",\"publisher\":\"vendor\",\"tier\":\"community\","                          \
	"\"installed\":\"1.0.0\",\"available\":\"1.1.0\",\"state\":\"outdated\",\"installable\":false,"                \
	"\"receipt\":false,\"listing\":\"https://example.invalid/hands\",\"aliases\":[],\"recommended\":false,"        \
	"\"detected\":\"none\",\"size\":0,\"download\":0,\"compatible\":true,\"prerequisites\":[]}"
#define ROW_CONV_OLD                                                                                                   \
	"{\"id\":\"open-conv\",\"name\":\"Open conversion provider\",\"class\":\"conversion_provider\","               \
	"\"registered_id\":\"open-conv\",\"publisher\":\"displayxr\",\"tier\":\"verified\",\"installed\":\"0.4.0\","   \
	"\"available\":\"0.5.0\",\"state\":\"outdated\",\"installable\":true,\"receipt\":true,"                        \
	"\"aliases\":[],\"recommended\":true,\"detected\":\"none\",\"size\":1000,\"download\":1000,"                   \
	"\"compatible\":true,\"prerequisites\":[]}"

/*
 * The "Fixture runtime" licence texts, as bytes (base64) with their real
 * SHA-256: the CLI hashes and decodes what it is given. Fixture texts only.
 *   v1      "FIXTURE LICENCE TEXT v1\n", UTF-8 (the default catalog)
 *   v2      "FIXTURE LICENCE TEXT v2\n", UTF-8 (`--catalog revised`: the plan still names v1)
 *   utf16   UTF-16LE with its BOM, "FIXTURE LIZENZ \u00dc v1\n" (`--catalog utf16`)
 *   nul     "FIXTURE\0TEXT\n": no front end can show it (`--catalog nul`)
 * `--catalog lying`: the utf16 bytes, declared "utf-8". `--catalog forged`: the
 * v1 hash claimed over the v2 bytes.
 */
#define FAKE_TERMS_SHA "f8f82e30c41bd24ea944f71d688deea791aab9256bafaba683e6a1fdc37e2de1"
#define FAKE_TERMS_B64 "RklYVFVSRSBMSUNFTkNFIFRFWFQgdjEK"
#define FAKE_TERMS_SHA_REVISED "f271d28b17a9de48a91a2995838a5527003005d6e026f76f8aa847487bb061f1"
#define FAKE_TERMS_B64_REVISED "RklYVFVSRSBMSUNFTkNFIFRFWFQgdjIK"
#define FAKE_TERMS_SHA_UTF16 "afdc87dc7e883b1203bf6351f6a286da460a7229b563cebcd40eb6c22faf891b"
#define FAKE_TERMS_B64_UTF16 "//5GAEkAWABUAFUAUgBFACAATABJAFoARQBOAFoAIADcACAAdgAxAAoA"
#define FAKE_TERMS_SHA_NUL "f0db901ce214a5d487eeaec7efdb6dd7757f09d16301c26e11af1792bd5a4fca"
#define FAKE_TERMS_B64_NUL "RklYVFVSRQBURVhUCg=="

static dxr_log_channel_t g_channel = DXR_LOG_CHANNEL_NONE; //!< `--log-pipe <token>`
static bool g_accepted = false;         //!< `--accept-license "Fixture runtime=<the plan's hash>"` was given
static const char *g_accept_arg = NULL; //!< the last `--accept-license` value
static const char *g_catalog = "";      //!< `--catalog <word>`: which fixture

//! The hash the plan of `licensed` names: the text of the catalog the call uses.
static const char *
plan_terms_sha(void)
{
	if (strcmp(g_catalog, "utf16") == 0 || strcmp(g_catalog, "lying") == 0) {
		return FAKE_TERMS_SHA_UTF16;
	}
	if (strcmp(g_catalog, "nul") == 0) {
		return FAKE_TERMS_SHA_NUL;
	}
	return FAKE_TERMS_SHA; // the default, `revised` (the link serves v2 now) and `forged`
}
static bool g_mute = false;                                //!< `--catalog mute`: no `result:` lines

static void
channel_put(const char *line)
{
	if (g_channel != DXR_LOG_CHANNEL_NONE && !dxr_log_channel_write(g_channel, line, strlen(line))) {
		dxr_log_channel_close(g_channel);
		g_channel = DXR_LOG_CHANNEL_NONE;
	}
}

static bool
is_admin(void)
{
	const char *v = getenv("FAKE_DXR_GET_ADMIN");
	return v != NULL && strcmp(v, "1") == 0;
}

//! A message: stderr, and the front end's pipe when there is one.
static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (g_mute && strncmp(line, "result: ", 8) == 0) {
		return;
	}
	fputs(line, stderr);
	channel_put(line);
}

//! `--catalog flood`: far more than a front end keeps, to the pipe only.
static void
flood(bool on)
{
	for (int i = 0; on && i < 3000; i++) {
		char line[128];
		(void)snprintf(line, sizeof(line),
		               "filler line %04d ........................................................."
		               "..............................\n",
		               i);
		channel_put(line);
	}
}

static void
plan(char *out, size_t cap, const char *id, const char *action, int gate, const char *gate_reason)
{
	size_t n = (size_t)snprintf(out, cap, "{\"for\":\"%s\",\"schema\":2,\"gate\":%d,", id, gate);
	if (gate_reason != NULL) {
		n += (size_t)snprintf(out + n, cap - n, "\"gate_reason\":\"%s\",", gate_reason);
	}
	n += (size_t)snprintf(out + n, cap - n, "\"total_size\":1000,\"total_download\":1000,\"actions\":[");
	if (strcmp(id, "--default") == 0) {
		n += (size_t)snprintf(
		    out + n, cap - n,
		    "{\"component\":\"open-conv\",\"installed\":null,\"state\":\"missing\",\"target\":\"0.5.0\","
		    "\"size\":1000,\"id\":\"open-conv\",\"kind\":\"item\",\"action\":\"install\",\"download\":1000},"
		    "{\"component\":\"leia_plugin\",\"installed\":\"2.22.0\",\"state\":\"too_old\","
		    "\"target\":\"2.23.0\",\"size\":31457280,\"id\":\"leia-sr\",\"kind\":\"item\","
		    "\"action\":\"upgrade\",\"download\":31457280}");
	} else {
		n += (size_t)snprintf(
		    out + n, cap - n,
		    "{\"component\":\"%s\",\"installed\":%s,\"state\":\"%s\",\"target\":\"9.9.9\",\"size\":1000,"
		    "\"id\":\"%s\",\"kind\":\"item\",\"action\":\"%s\",\"download\":1000}",
		    id, strcmp(action, "install") == 0 ? "null" : "\"1.0.0\"",
		    strcmp(action, "none") == 0 ? "ok" : "missing", id, action);
	}
	(void)snprintf(out + n, cap - n, "],\"prerequisites\":[]}");
}

//! One `install` item: its exit code, result word, and plan (empty when the engine prints none).
static int
install_item(const char *id, char *plan_out, size_t cap, const char **word)
{
	static const struct
	{
		const char *id;
		int code;
	} plain[] = {{"badsig", 11}, {"dlfail", 20}, {"verify", 21}, {"child", 30}};
	plan_out[0] = '\0';
	*word = "failed";
	for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
		if (strcmp(id, plain[i].id) == 0) {
			return plain[i].code;
		}
	}
	if (strcmp(id, "incompat") == 0) {
		plan(plan_out, cap, id, "skip", 41, "needs runtime 3.0.0, 2.60.0 is installed");
		*word = "incompatible";
		return 41;
	}
	if (strcmp(id, "browser") == 0) {
		plan(plan_out, cap, id, "none", 0, NULL);
		*word = "nothing_to_do";
		return 0;
	}
	if (strcmp(id, "licensed") == 0) {
		const char *sha = plan_terms_sha();
		const bool need = !g_accepted;
		(void)snprintf(
		    plan_out, cap,
		    "{\"for\":\"licensed\",\"schema\":2,\"gate\":0,\"total_size\":1000,\"total_download\":1000,"
		    "\"needs_acceptance\":%s,\"actions\":["
		    "{\"component\":\"Fixture runtime\",\"installed\":null,\"state\":\"missing\",\"target\":\"1.0.0\","
		    "\"size\":500,\"id\":\"licensed\",\"kind\":\"external\",\"action\":\"install\",\"download\":500},"
		    "{\"component\":\"licensed\",\"installed\":null,\"state\":\"missing\",\"target\":\"9.9.9\","
		    "\"size\":500,\"id\":\"licensed\",\"kind\":\"item\",\"action\":\"install\",\"download\":500}],"
		    "\"prerequisites\":[{\"name\":\"Fixture runtime\",\"for\":\"licensed\",\"met\":false,"
		    "\"installable\":true,\"replaceable\":false,\"action\":\"install\","
		    "\"terms_url\":\"https://example.invalid/fixture/EULA.txt\",\"terms_sha256\":\"%s\","
		    "\"terms_size\":24,\"terms_accepted\":%s,\"needs_acceptance\":%s}]}",
		    need ? "true" : "false", sha, need ? "false" : "true", need ? "true" : "false");
		if (need) {
			*word = "needs_acceptance";
			return 44;
		}
		*word = is_admin() ? "installed" : "needs_elevation";
		return is_admin() ? 0 : 50;
	}
	if (strcmp(id, "licensed-current") == 0) {
		const bool need = !g_accepted;
		(void)snprintf(
		    plan_out, cap,
		    "{\"for\":\"licensed-current\",\"schema\":2,\"gate\":0,\"total_size\":500,\"total_download\":500,"
		    "\"needs_acceptance\":%s,\"prerequisites_only\":true,\"actions\":["
		    "{\"component\":\"Fixture runtime\",\"installed\":null,\"state\":\"missing\",\"target\":\"1.0.0\","
		    "\"size\":500,\"id\":\"licensed-current\",\"kind\":\"external\",\"action\":\"install\","
		    "\"download\":500},"
		    "{\"component\":\"licensed-current\",\"installed\":\"9.9.9\",\"state\":\"ok\",\"target\":\"9.9.9\","
		    "\"size\":0,\"id\":\"licensed-current\",\"kind\":\"item\",\"action\":\"none\",\"download\":0}],"
		    "\"prerequisites\":[{\"name\":\"Fixture runtime\",\"for\":\"licensed-current\",\"met\":false,"
		    "\"installable\":true,\"replaceable\":false,\"action\":\"install\","
		    "\"terms_url\":\"https://example.invalid/fixture/EULA.txt\",\"terms_sha256\":\"%s\","
		    "\"terms_size\":24,\"terms_accepted\":%s,\"needs_acceptance\":%s}]}",
		    need ? "true" : "false", FAKE_TERMS_SHA, need ? "false" : "true", need ? "true" : "false");
		if (need) {
			*word = "needs_acceptance";
			return 44;
		}
		*word = is_admin() ? "prerequisite_installed" : "needs_elevation";
		return is_admin() ? 0 : 50;
	}
	if (strcmp(id, "unrecorded") == 0) {
		plan(plan_out, cap, id, "install", 0, NULL);
		*word = is_admin() ? "installed_unrecorded" : "needs_elevation";
		return is_admin() ? 45 : 50;
	}
	if (strcmp(id, "nofetch") == 0) {
		plan(plan_out, cap, id, "skip", 40, "no signed Windows build");
		*word = is_admin() ? "not_fetchable" : "needs_elevation";
		return is_admin() ? 40 : 50;
	}
	plan(plan_out, cap, id, strcmp(id, "open-conv") == 0 ? "install" : "upgrade", 0, NULL);
	*word = is_admin() ? "installed" : "needs_elevation";
	return is_admin() ? 0 : 50;
}

static int
uninstall_item(const char *id, char *obj, size_t cap)
{
	int code = 42;
	const char *result = "not_installed";
	const char *detail = "dxr-get has no receipt for it";
	if (strcmp(id, "browser") == 0) {
		code = 43;
		result = "no_uninstall_command";
		detail = "remove it from Windows Settings";
	} else if (strcmp(id, "leia-sr") == 0 || strcmp(id, "open-conv") == 0) {
		code = is_admin() ? 0 : 50;
		result = is_admin() ? "uninstalled" : "needs_elevation";
		detail = is_admin() ? "removed" : "run it elevated";
	}
	(void)snprintf(obj, cap, "{\"id\":\"%s\",\"result\":\"%s\",\"exit\":%d,\"detail\":\"%s\"}", id, result, code,
	               detail);
	say("%s: %s -- %s\n", id, result, detail);
	return code;
}

int
main(int argc, char **argv)
{
	const char *log = getenv("FAKE_DXR_GET_LOG");
	if (log != NULL && log[0] != '\0') {
		FILE *f = fopen(log, "ab");
		if (f != NULL) {
			for (int i = 1; i < argc; i++) {
				// The `--log-pipe` token is random: record that it was given, not what.
				const bool path = i > 1 && strcmp(argv[i - 1], "--log-pipe") == 0;
				fprintf(f, "%s%s", i > 1 ? "|" : "", path ? "<log>" : argv[i]);
			}
			fprintf(f, "\n");
			fclose(f);
		}
	}

	const char *cmd = NULL;
	const char *ids[MAX_IDS];
	int n_ids = 0;
	bool json = false, installed = false, use_default = false;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "--catalog") == 0 && i + 1 < argc) {
			g_catalog = argv[++i];
		} else if (strcmp(a, "--log-pipe") == 0 && i + 1 < argc) {
			if (!dxr_log_token_ok(argv[++i])) {
				return 2;
			}
			g_channel = dxr_log_channel_open(argv[i]);
		} else if (strcmp(a, "--json") == 0) {
			json = true;
		} else if (strcmp(a, "--no-runtime") == 0) {
			// accepted; the fake has no runtime to move
		} else if (strcmp(a, "--accept-license") == 0 && i + 1 < argc) {
			g_accept_arg = argv[++i];
		} else if ((strcmp(a, "--front-end") == 0 || strcmp(a, "--accepted-by") == 0) && i + 1 < argc) {
			i++; // evidence only
		} else if (strcmp(a, "--installed") == 0) {
			installed = true;
		} else if (strcmp(a, "--default") == 0) {
			use_default = true;
		} else if (a[0] == '-') {
			return 2;
		} else if (cmd == NULL) {
			cmd = a;
		} else if (n_ids < MAX_IDS) {
			ids[n_ids++] = a;
		} else {
			return 2;
		}
	}
	if (cmd == NULL) {
		return 2;
	}
	if (g_accept_arg != NULL) {
		char want[100];
		(void)snprintf(want, sizeof(want), "Fixture runtime=%s", plan_terms_sha());
		g_accepted = strcmp(g_accept_arg, want) == 0;
	}
	const char *arg = n_ids > 0 ? ids[0] : NULL;
	const bool many = n_ids > 1;
	if (many && strcmp(cmd, "install") != 0 && strcmp(cmd, "uninstall") != 0) {
		return 2;
	}

	if (strcmp(cmd, "terms") == 0) {
		if (arg == NULL || strcmp(arg, "Fixture runtime") != 0) {
			return 40;
		}
		// What the catalog's link serves: its hash (the engine verified it against
		// the catalog, so `sha256` is that too), its bytes and the encoding found.
		const char *sha = FAKE_TERMS_SHA, *b64 = FAKE_TERMS_B64, *enc = "\"utf-8\"";
		const char *claimed = NULL; // `forged`: a hash claimed over other bytes
		int code = 0;
		if (strcmp(g_catalog, "revised") == 0) {
			sha = FAKE_TERMS_SHA_REVISED, b64 = FAKE_TERMS_B64_REVISED;
		} else if (strcmp(g_catalog, "utf16") == 0) {
			sha = FAKE_TERMS_SHA_UTF16, b64 = FAKE_TERMS_B64_UTF16, enc = "\"utf-16le\"";
		} else if (strcmp(g_catalog, "lying") == 0) {
			sha = FAKE_TERMS_SHA_UTF16, b64 = FAKE_TERMS_B64_UTF16;
		} else if (strcmp(g_catalog, "nul") == 0) {
			sha = FAKE_TERMS_SHA_NUL, b64 = FAKE_TERMS_B64_NUL, enc = "null", code = 21;
		} else if (strcmp(g_catalog, "forged") == 0) {
			b64 = FAKE_TERMS_B64_REVISED, claimed = FAKE_TERMS_SHA;
		}
		if (json) {
			printf(
			    "{\"name\":\"Fixture runtime\",\"url\":\"https://example.invalid/fixture/EULA.txt\","
			    "\"sha256\":\"%s\",\"size\":24,\"actual_sha256\":\"%s\",\"verified\":true,"
			    "\"accepted\":false,\"bytes_base64\":\"%s\",\"encoding\":%s,\"displayable\":%s%s}\n",
			    claimed != NULL ? claimed : sha, claimed != NULL ? claimed : sha, b64, enc,
			    code == 0 ? "true" : "false",
			    code == 0 ? "" : ",\"display_error\":\"a NUL character (at byte 7)\"");
		}
		return code;
	}
	if (strcmp(cmd, "list") == 0 && installed) {
		printf(
		    "{\"installed\":["
		    "{\"id\":\"leia-sr\",\"name\":\"Leia SR display processor\",\"class\":\"display_processor\","
		    "\"version\":\"2.22.0\",\"install_time\":\"2026-11-20T10:00:00Z\",\"can_uninstall\":true},"
		    "{\"id\":\"open-conv\",\"name\":\"Open conversion provider\",\"class\":\"conversion_provider\","
		    "\"version\":\"0.5.0\",\"install_time\":\"2026-11-21T10:00:00Z\",\"can_uninstall\":false},"
		    "{\"id\":\"browser\",\"name\":\"DisplayXR Browser\",\"class\":\"app\",\"version\":\"1.10.5\","
		    "\"install_time\":\"2026-11-19T10:00:00Z\",\"can_uninstall\":false}]}\n");
		return 0;
	}
	if (strcmp(g_catalog, "slow") == 0) {
		nap_ms(5000);
	}
	if (strcmp(g_catalog, "offline") == 0) {
		say("OFFLINE: the DisplayXR catalog could not be reached (or it has expired).\n");
		if (json) {
			printf(
			    "{\"offline\":true,\"reason\":\"catalog unreachable or expired\",\"skipped\":[\"%s\"],"
			    "\"retry\":\"dxr-get %s\"}\n",
			    arg != NULL ? arg : cmd, cmd);
		}
		return 10;
	}
	if (strcmp(cmd, "list") == 0) {
		if (strcmp(g_catalog, "garbage") == 0) {
			printf("this is not JSON\n");
			return 0;
		}
		if (!json) {
			printf("ID CLASS INSTALLED AVAILABLE STATE\n");
			return 0;
		}
		printf("{\"schema\":2,\"items\":[" ROW_RUNTIME "," ROW_LEIA "," ROW_CONV "," ROW_BROWSER "," ROW_LINKOUT
		       "]}\n");
		return 0;
	}
	if (strcmp(cmd, "outdated") == 0) {
		if (strcmp(g_catalog, "current") == 0) {
			printf("{\"schema\":2,\"outdated\":[]}\n");
			return 0;
		}
		if (strcmp(g_catalog, "two") == 0) { // two plug-ins to update, and the runtime
			printf("{\"schema\":2,\"outdated\":[" ROW_RUNTIME "," ROW_LEIA "," ROW_CONV_OLD "]}\n");
			return 0;
		}
		printf("{\"schema\":2,\"outdated\":[" ROW_RUNTIME "," ROW_LEIA "," ROW_LINKOUT "]}\n");
		return 0;
	}

	if (strcmp(g_catalog, "garbage") == 0 && (strcmp(cmd, "install") == 0 || strcmp(cmd, "uninstall") == 0)) {
		printf("this is not JSON\n");
		return 0;
	}
	const bool flooding = many && strcmp(g_catalog, "flood") == 0;
	g_mute = many && strcmp(g_catalog, "mute") == 0;

	static char doc[4096];
	if (strcmp(cmd, "install") == 0) {
		const char *word = "";
		if (!many) {
			const char *id = use_default ? "--default" : arg;
			if (id == NULL) {
				return 2;
			}
			const int code = install_item(id, doc, sizeof(doc), &word);
			if (json && doc[0] != '\0') {
				printf("%s\n", doc);
			} else if (!json) {
				printf("PLAN TEXT for %s\n", id);
			}
			say("%s: %s\n", id, word);
			return code;
		}
		int first = 0;
		static char items[MAX_IDS * 4200];
		size_t n = 0;
		for (int i = 0; i < n_ids; i++) {
			const int code = install_item(ids[i], doc, sizeof(doc), &word);
			flood(flooding);
			say("result: %s: %d %s\n", ids[i], code, word);
			first = first == 0 ? code : first;
			n += (size_t)snprintf(items + n, sizeof(items) - n,
			                      "%s{\"id\":\"%s\",\"exit\":%d,\"result\":\"%s\"%s%s}", i > 0 ? "," : "",
			                      ids[i], code, word, doc[0] != '\0' ? ",\"plan\":" : "", doc);
		}
		if (json) {
			printf("{\"exit\":%d,\"items\":[%s]}\n", first, items);
		}
		return first;
	}
	if (strcmp(cmd, "uninstall") == 0 && arg != NULL) {
		if (!many) {
			const int code = uninstall_item(arg, doc, sizeof(doc));
			if (json) {
				printf("%s\n", doc);
			}
			return code;
		}
		int first = 0;
		static char items[MAX_IDS * 512];
		size_t n = 0;
		for (int i = 0; i < n_ids; i++) {
			const int code = uninstall_item(ids[i], doc, sizeof(doc));
			flood(flooding);
			say("result: %s: %d %s\n", ids[i], code, code == 0 ? "uninstalled" : "not_uninstalled");
			first = first == 0 ? code : first;
			n += (size_t)snprintf(items + n, sizeof(items) - n, "%s%s", i > 0 ? "," : "", doc);
		}
		if (json) {
			printf("{\"exit\":%d,\"items\":[%s]}\n", first, items);
		}
		return first;
	}
	return 2;
}
