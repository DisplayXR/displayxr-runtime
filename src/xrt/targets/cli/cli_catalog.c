// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli catalog`: the decisions (no operating-system calls).
 *
 * See cli_catalog.h. Spec: docs/specs/runtime/dxr-get.md § displayxr-cli catalog.
 *
 * @ingroup targets_cli
 */

#include "cli_catalog.h"

#include "get_signers.h"
#include "get_terms_text.h"
#include "util/u_sha256.h"

#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

//! The read-only verbs: the engine's own HTTP bounds add up to a few minutes at worst.
#define READ_TIMEOUT_MS (10u * 60u * 1000u)
//! The verbs that run installers: the engine waits up to one hour per installer.
#define CHANGE_TIMEOUT_MS (2u * 60u * 60u * 1000u)

#define MAX_ENGINE_ARGS (14 + CLI_CATALOG_MAX_IDS + 2 * CLI_CATALOG_MAX_ACCEPT)
//! The most lines of an engine log this CLI shows a person. Every line is still read for results.
#define MAX_LOG_LINES 400

/*
 *
 * Exit codes.
 *
 */

const char *
cli_catalog_exit_message(int code)
{
	switch (code) {
	case 0: return "done";
	case 2: return "dxr-get did not accept the arguments (is it the version this CLI was built with?)";
	case 10: return "offline: the catalog could not be reached, or it has expired; nothing was changed";
	case 11: return "the catalog's signature was refused (or its serial is older than one already accepted)";
	case 20: return "a download failed after every retry; nothing was installed, and the same command resumes it";
	case 21:
		return "verification failed: the size, the SHA-256 or the signer of a download (or the text of a "
		       "licence) is not the catalog's";
	case 30: return "an installer or uninstaller failed, or left the component as it was";
	case 40: return "not available: the catalog has no signed build of it for this machine, or does not list it";
	case 41: return "not compatible with the installed runtime (version range or class ABI)";
	case 42: return "not installed through the catalog: there is no install receipt for it";
	case 43: return "cannot be uninstalled here: no uninstall command was recorded, or other items require it";
	case 44: return "a prerequisite's licence must be accepted first; nothing was installed";
	case 45:
		return "installed, but the evidence of the licence acceptance could not be recorded; it will be "
		       "asked for again";
	case 49: return "a prerequisite is in use by another program, so it was not updated; nothing was changed";
	case 50: return "needs an elevated process";
	case 52: return "a prerequisite was not updated: its installer ended, and the new build is not there";
	case CLI_CATALOG_EXIT_NO_ENGINE: return "the install engine (dxr-get) is not available";
	case CLI_CATALOG_EXIT_SPAWN: return "dxr-get could not be started";
	case CLI_CATALOG_EXIT_TIMEOUT: return "dxr-get was still running when the wait ended";
	case CLI_CATALOG_EXIT_BAD_OUTPUT: return "dxr-get's output was not the JSON document expected";
	case CLI_CATALOG_EXIT_NOT_FROM_HERE:
		return "cannot be done from this CLI: use the DisplayXR runtime installer or the bundle";
	case CLI_CATALOG_EXIT_ENGINE_UNTRUSTED:
#ifdef _WIN32
		return "dxr-get.exe is not validly signed, so it was not started elevated";
#else
		return "dxr-get is not a root-owned installed engine, so it was not started elevated";
#endif
	default: return "dxr-get ended with an exit code this CLI does not know";
	}
}

/*
 *
 * What to expect after a change.
 *
 */

const char *
cli_catalog_expectation(const char *item_class)
{
	if (item_class == NULL) {
		return NULL;
	}
	// What is said here is what the code does: dxr-get stops the service and
	// its satellites and starts the service again around any item of a class
	// the runtime or the service loads (dxr-get.md § ensure-for, uninstall);
	// an app that hosts the runtime in-process discovers plug-ins when it
	// creates its instance; and the service chooses per class as
	// service/main.c's component watch describes.
	if (strcmp(item_class, "display_processor") == 0) {
		return "dxr-get stopped the DisplayXR service and started it again, so the service has probed its "
		       "displays with the new set. An app that was already running keeps the display processor it "
		       "started with: the change applies at its next session. Check: displayxr-cli dp list";
	}
	if (strcmp(item_class, "input_provider") == 0) {
		return "dxr-get stopped the DisplayXR service and started it again, so the service has loaded the "
		       "new set of input providers. An app that was already running in-process picks it up at its "
		       "next launch. Check: displayxr-cli input list";
	}
	if (strcmp(item_class, "conversion_provider") == 0) {
		return "dxr-get stopped the DisplayXR service and started it again, so the next conversion stream "
		       "or job selects among the new set. Check: displayxr-cli conv list";
	}
	if (strcmp(item_class, "tracking_provider") == 0) {
		return "The service picks its viewer-tracking provider once per run; dxr-get stopped it and "
		       "started it again, so it has picked again. An app that was already running in-process picks "
		       "at its next launch. Check: displayxr-cli tracking list";
	}
	if (strcmp(item_class, "workspace_controller") == 0) {
		return "dxr-get stopped the DisplayXR service and started it again, so the service has read the "
		       "controller registrations again. Check: displayxr-cli workspace list";
	}
	if (strcmp(item_class, "runtime") == 0) {
		return "The runtime was replaced: close and start again any app that was running.";
	}
	if (strcmp(item_class, "companion") == 0) {
		return "dxr-get stopped the DisplayXR service and started it again around the change.";
	}
	return NULL;
}

/*
 *
 * Windows command-line quoting.
 *
 */

bool
cli_catalog_quote_arg(const char *arg, char *out, size_t cap)
{
	size_t n = 0;
#define PUT(c)                                                                                                         \
	do {                                                                                                           \
		if (n + 1 >= cap) {                                                                                    \
			return false;                                                                                  \
		}                                                                                                      \
		out[n++] = (c);                                                                                        \
	} while (0)

	if (cap == 0) {
		return false;
	}
	const bool plain = arg[0] != '\0' && strpbrk(arg, " \t\n\v\"") == NULL;
	if (plain) {
		for (const char *p = arg; *p != '\0'; p++) {
			PUT(*p);
		}
		out[n] = '\0';
		return true;
	}
	PUT('"');
	for (const char *p = arg;; p++) {
		size_t slashes = 0;
		while (*p == '\\') {
			p++;
			slashes++;
		}
		if (*p == '\0') {
			// Backslashes before the closing quote are doubled, or they would escape it.
			for (size_t i = 0; i < slashes * 2; i++) {
				PUT('\\');
			}
			break;
		}
		if (*p == '"') {
			for (size_t i = 0; i < slashes * 2 + 1; i++) {
				PUT('\\');
			}
			PUT('"');
		} else {
			for (size_t i = 0; i < slashes; i++) {
				PUT('\\');
			}
			PUT(*p);
		}
	}
	PUT('"');
	out[n] = '\0';
	return true;
#undef PUT
}

/*
 *
 * Arguments.
 *
 */

void
cli_catalog_print_usage(FILE *f)
{
	fprintf(
	    f,
	    "Usage: displayxr-cli catalog <list|show|install|uninstall|update|outdated> [--json]\n"
	    "  list [--installed]           Every catalog item: installed and available version, state, and the\n"
	    "                               licence state of installed plug-ins. --installed: only what was\n"
	    "                               installed through the catalog (the receipts; needs no network).\n"
	    "  outdated                     The installed items the catalog has a newer build of.\n"
	    "  show <id>                    One item: publisher, tier, versions, compatibility, prerequisites.\n"
	    "  install <id>... | --default  Install items and what they need. --default: the catalog's\n"
	    "                               recommended set plus the plug-ins of the hardware that is attached.\n"
	    "                               The runtime itself is never installed or replaced (--no-runtime is\n"
	    "                               always passed): an item that needs a newer runtime is refused, 41.\n"
	    "  uninstall <id>...            Remove items that were installed through the catalog.\n"
	    "  update <id>... | --all       Install the catalog's version of items 'outdated' reports.\n"
	    "Third-party licences: a prerequisite installed with an item (a vendor runtime) is installed only\n"
	    "once its licence is accepted. At a terminal, install and update show it and ask you to type\n"
	    "'I agree'; otherwise pass --accept-license \"<name>=<sha256>\" (the plan names both). An\n"
	    "acceptance is recorded on this machine; revised terms are asked for again.\n"
	    "Options:\n"
	    "  --accept-license <name>=<sha256>\n"
	    "                               install / update: you have read and accept the licence of that\n"
	    "                               prerequisite, the text with that SHA-256. Repeatable.\n"
	    "  --json                       One JSON document on stdout: this CLI's envelope around dxr-get's own.\n"
	    "  --elevate | --no-elevate     install / uninstall / update need an elevated process. From a\n"
	    "                               terminal dxr-get is started elevated: one consent prompt for the\n"
	    "                               whole command. With --json, or when not at a terminal, it is not:\n"
	    "                               exit 50, unless --elevate is given. --no-elevate: never.\n"
	    "  --allow-unsigned-engine      Development builds only. dxr-get is started elevated only when it\n"
	    "                               is trusted: on Windows Authenticode-signed by a DisplayXR signer (and\n"
	    "                               by this CLI's own signer, when the CLI is signed); on Linux a root-owned\n"
	    "                               file only root can replace (the installed package). Otherwise exit 65.\n"
	    "                               This lifts that check, and nothing else does: --elevate does not imply "
	    "it.\n"
	    "  --allow-runtime              Not available yet (exit 64). Replacing the runtime as part of an\n"
	    "                               install needs an engine that does not run from the runtime's own\n"
	    "                               directory; 'install runtime' and 'update runtime' are refused for\n"
	    "                               the same reason. Use the runtime installer or the bundle.\n"
	    "  --timeout <seconds>          How long to wait for the engine (default 600 for list / show /\n"
	    "                               outdated, 7200 for the verbs that install).\n"
	    "  --catalog <url|file>         Another catalog, handed to dxr-get; it must still be signed.\n"
	    "The work is done by dxr-get (Windows and Linux; macOS has no install engine yet). Linux elevates\n"
	    "with pkexec, or run the command as root (sudo). Exit codes are\n"
	    "dxr-get's: 0 ok, 10 offline, 11 catalog signature, 20 download, 21 verification, 30 installer failed,\n"
	    "40 not available, 41 not compatible, 42 not installed, 43 cannot uninstall, 44 a licence is not\n"
	    "accepted, 45 installed but the acceptance was not recorded, 50 needs elevation;\n"
	    "and this CLI's: 60 no engine, 61 engine did not start, 62 timed out, 63 unexpected engine output,\n"
	    "64 cannot be done from this CLI (the runtime itself), 65 engine not signed for an elevated start.\n");
}

static bool
fail(char *err, size_t cap, const char *fmt, const char *a)
{
	(void)snprintf(err, cap, fmt, a);
	return false;
}

bool
cli_catalog_parse(int argc, const char **argv, struct cli_catalog_request *out, char *err, size_t err_cap)
{
	static const struct
	{
		const char *name;
		enum cli_catalog_verb verb;
	} verbs[] = {
	    {"list", CLI_CATALOG_VERB_LIST},       {"show", CLI_CATALOG_VERB_SHOW},
	    {"install", CLI_CATALOG_VERB_INSTALL}, {"uninstall", CLI_CATALOG_VERB_UNINSTALL},
	    {"update", CLI_CATALOG_VERB_UPDATE},   {"outdated", CLI_CATALOG_VERB_OUTDATED},
	};
	memset(out, 0, sizeof(*out));
	err[0] = '\0';
	if (argc < 3) {
		return fail(err, err_cap, "%s", "a verb is needed");
	}
	for (size_t i = 0; i < ARRAY_SIZE(verbs); i++) {
		if (strcmp(argv[2], verbs[i].name) == 0) {
			out->verb = verbs[i].verb;
			out->verb_name = verbs[i].name;
		}
	}
	if (out->verb == CLI_CATALOG_VERB_NONE) {
		return fail(err, err_cap, "unknown verb '%s'", argv[2]);
	}
	// Nothing with a control character goes to the engine: it refuses it too.
	for (int i = 3; i < argc; i++) {
		for (const unsigned char *p = (const unsigned char *)argv[i]; *p != '\0'; p++) {
			if (*p < 0x20 || *p == 0x7F) {
				return fail(err, err_cap, "%s", "an argument holds a control character");
			}
		}
	}
	for (int i = 3; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "--json") == 0) {
			out->json = true;
		} else if (strcmp(a, "--elevate") == 0) {
			out->elevate = true;
		} else if (strcmp(a, "--no-elevate") == 0) {
			out->no_elevate = true;
		} else if (strcmp(a, "--allow-runtime") == 0) {
			out->allow_runtime = true;
		} else if (strcmp(a, "--allow-unsigned-engine") == 0) {
			out->allow_unsigned_engine = true;
		} else if (strcmp(a, "--installed") == 0) {
			out->installed = true;
		} else if (strcmp(a, "--default") == 0) {
			out->use_default = true;
		} else if (strcmp(a, "--all") == 0) {
			out->all = true;
		} else if (strcmp(a, "--catalog") == 0 && i + 1 < argc) {
			out->catalog = argv[++i];
		} else if (strcmp(a, "--accept-license") == 0 && i + 1 < argc) {
			const char *v = argv[++i];
			const char *eq = strrchr(v, '=');
			if (eq == NULL || eq == v || strlen(eq + 1) != 64 ||
			    strspn(eq + 1, "0123456789abcdefABCDEF") != 64) {
				return fail(err, err_cap,
				            "--accept-license takes <prerequisite name>=<64 hex digits of the licence "
				            "text's SHA-256>, not '%s'",
				            v);
			}
			if (out->n_accept >= CLI_CATALOG_MAX_ACCEPT) {
				return fail(err, err_cap, "%s", "too many --accept-license on one command line");
			}
			out->accept[out->n_accept++] = v;
		} else if (strcmp(a, "--timeout") == 0 && i + 1 < argc) {
			char *end = NULL;
			const long v = strtol(argv[++i], &end, 10);
			if (end == argv[i] || *end != '\0' || v <= 0 || v > 24 * 60 * 60) {
				return fail(err, err_cap, "--timeout needs a number of seconds (1..86400), not '%s'",
				            argv[i]);
			}
			out->timeout_s = (uint32_t)v;
		} else if (a[0] == '-') {
			return fail(err, err_cap, "unknown option '%s'", a);
		} else if (out->n_ids >= CLI_CATALOG_MAX_IDS) {
			return fail(err, err_cap, "%s", "too many items on one command line");
		} else {
			out->ids[out->n_ids++] = a;
		}
	}

	const enum cli_catalog_verb v = out->verb;
	const bool changes =
	    v == CLI_CATALOG_VERB_INSTALL || v == CLI_CATALOG_VERB_UNINSTALL || v == CLI_CATALOG_VERB_UPDATE;
	if (out->installed && v != CLI_CATALOG_VERB_LIST) {
		return fail(err, err_cap, "--installed belongs to 'list', not '%s'", out->verb_name);
	}
	if (out->use_default && v != CLI_CATALOG_VERB_INSTALL) {
		return fail(err, err_cap, "--default belongs to 'install', not '%s'", out->verb_name);
	}
	if (out->all && v != CLI_CATALOG_VERB_UPDATE) {
		return fail(err, err_cap, "--all belongs to 'update', not '%s'", out->verb_name);
	}
	if (out->n_accept > 0 && v != CLI_CATALOG_VERB_INSTALL && v != CLI_CATALOG_VERB_UPDATE) {
		return fail(err, err_cap, "--accept-license belongs to 'install' and 'update', not '%s'",
		            out->verb_name);
	}
	if ((out->elevate || out->no_elevate || out->allow_runtime || out->allow_unsigned_engine) && !changes) {
		return fail(err, err_cap,
		            "'%s' changes nothing: --elevate, --no-elevate, --allow-runtime and "
		            "--allow-unsigned-engine do not apply",
		            out->verb_name);
	}
	if (out->elevate && out->no_elevate) {
		return fail(err, err_cap, "%s", "--elevate and --no-elevate exclude each other");
	}
	if (out->allow_runtime && v == CLI_CATALOG_VERB_UNINSTALL) {
		return fail(err, err_cap, "%s", "--allow-runtime does not apply to 'uninstall'");
	}
	switch (v) {
	case CLI_CATALOG_VERB_LIST:
	case CLI_CATALOG_VERB_OUTDATED:
		if (out->n_ids != 0) {
			return fail(err, err_cap, "'%s' takes no item", out->verb_name);
		}
		break;
	case CLI_CATALOG_VERB_SHOW:
		if (out->n_ids != 1) {
			return fail(err, err_cap, "%s", "'show' needs exactly one item id");
		}
		break;
	case CLI_CATALOG_VERB_INSTALL:
		if ((out->n_ids > 0) == out->use_default) {
			return fail(err, err_cap, "%s", "'install' needs item ids, or --default (not both)");
		}
		break;
	case CLI_CATALOG_VERB_UNINSTALL:
		if (out->n_ids == 0) {
			return fail(err, err_cap, "%s", "'uninstall' needs an item id");
		}
		break;
	case CLI_CATALOG_VERB_UPDATE:
		if ((out->n_ids > 0) == out->all) {
			return fail(err, err_cap, "%s", "'update' needs item ids, or --all (not both)");
		}
		break;
	default: break;
	}
	return true;
}

uint32_t
cli_catalog_timeout_ms(const struct cli_catalog_request *req, bool changes_machine)
{
	if (req->timeout_s != 0) {
		return req->timeout_s * 1000u;
	}
	return changes_machine ? CHANGE_TIMEOUT_MS : READ_TIMEOUT_MS;
}

int
cli_catalog_engine_args(const struct cli_catalog_request *req,
                        const char *engine_verb,
                        const char *const *ids,
                        int n_ids,
                        bool no_runtime,
                        bool json,
                        const char *log_token,
                        const char **args,
                        int cap)
{
	int n = 0;
#define ADD(s)                                                                                                         \
	do {                                                                                                           \
		if (n < cap) {                                                                                         \
			args[n] = (s);                                                                                 \
		}                                                                                                      \
		n++;                                                                                                   \
	} while (0)

	if (req->catalog != NULL) {
		ADD("--catalog");
		ADD(req->catalog);
	}
	ADD(engine_verb);
	for (int i = 0; i < n_ids; i++) {
		ADD(ids[i]);
	}
	if (n_ids == 0 && strcmp(engine_verb, "install") == 0) {
		ADD("--default");
	}
	if (no_runtime) {
		ADD("--no-runtime");
	}
	if (json) {
		ADD("--json");
	}
	if (strcmp(engine_verb, "install") == 0 && req->n_accept > 0) {
		for (int i = 0; i < req->n_accept; i++) {
			ADD("--accept-license");
			ADD(req->accept[i]);
		}
		// Evidence the engine records with the acceptance: where it was given, and by whom.
		ADD("--front-end");
		ADD("cli");
		if (req->accepted_by != NULL && req->accepted_by[0] != '\0') {
			ADD("--accepted-by");
			ADD(req->accepted_by);
		}
	}
	if (log_token != NULL) {
		ADD("--log-pipe");
		ADD(log_token);
	}
	if (n < cap) {
		args[n] = NULL;
	}
	return n;
#undef ADD
}

bool
cli_catalog_engine_trusted(
    bool engine_signed, const char *engine_signer, bool self_signed, const char *self_signer, char *why, size_t cap)
{
	// The first-party signers dxr-get itself trusts (get_signers.h).
	static const char *const first_party[] = DXR_FIRST_PARTY_SIGNERS;
	if (!engine_signed) {
		(void)snprintf(why, cap, "dxr-get.exe carries no valid Authenticode signature");
		return false;
	}
	// Valid is not enough: anyone can have a valid signature. Whether or not
	// this CLI is signed, the engine's signer must be a first-party one.
	bool known = false;
	for (size_t i = 0; i < ARRAY_SIZE(first_party); i++) {
		known = known || (engine_signer != NULL && strcmp(engine_signer, first_party[i]) == 0);
	}
	if (!known) {
		(void)snprintf(why, cap, "dxr-get.exe is signed by \"%s\", which is not a DisplayXR signer",
		               engine_signer != NULL ? engine_signer : "");
		return false;
	}
	// And a signed CLI ships with an engine signed by the same publisher.
	if (self_signed &&
	    strcmp(engine_signer != NULL ? engine_signer : "", self_signer != NULL ? self_signer : "") != 0) {
		(void)snprintf(why, cap, "dxr-get.exe is signed by \"%s\", not by this CLI's signer \"%s\"",
		               engine_signer != NULL ? engine_signer : "", self_signer != NULL ? self_signer : "");
		return false;
	}
	if (cap > 0) {
		why[0] = '\0';
	}
	return true;
}

int
cli_catalog_parse_result_line(const char *line, char *id, size_t id_cap, int *code)
{
	static const char prefix[] = "result: ";
	if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
		return 0;
	}
	const char *p = line + sizeof(prefix) - 1;
	// `<id>: <code> <word>`. The id may itself hold ':', so the code is found from the right.
	const char *sep = NULL;
	for (const char *q = p; (q = strstr(q, ": ")) != NULL; q += 2) {
		if (q[2] >= '0' && q[2] <= '9') {
			sep = q;
		}
	}
	if (sep == NULL || sep == p || (size_t)(sep - p) >= id_cap) {
		return 0;
	}
	memcpy(id, p, (size_t)(sep - p));
	id[sep - p] = '\0';
	*code = atoi(sep + 2);
	return 1;
}

/*
 *
 * A run of the front end.
 *
 */

struct ctx
{
	const struct cli_catalog_ops *ops;
	const struct cli_catalog_request *req;
	cJSON *calls;    //!< every engine invocation, in order
	cJSON *items;    //!< the outcome per item, for the verbs that change the machine
	cJSON *receipts; //!< `list --installed --json`, read once; NULL until asked
	bool receipts_read;
	//! A licence was shown at this terminal and its question asked (install).
	bool prompted;
	int exit_code;      //!< the first failure
	char catalog[2048]; //!< `--catalog <file>` made absolute; empty: as given
	//! `--accept-license` values: the command line's, then what the person accepted at the prompt.
	char accept[CLI_CATALOG_MAX_ACCEPT][200];
	const char *accept_ptr[CLI_CATALOG_MAX_ACCEPT];
	int n_accept;
	char user[300]; //!< who runs this CLI, for the evidence; empty: unknown
};

static bool
is_url(const char *s)
{
	static const char *const schemes[] = {"https://", "http://"};
	for (size_t i = 0; i < ARRAY_SIZE(schemes); i++) {
		const size_t n = strlen(schemes[i]);
		bool same = strlen(s) >= n;
		for (size_t k = 0; same && k < n; k++) {
			const char ch = s[k] >= 'A' && s[k] <= 'Z' ? (char)(s[k] - 'A' + 'a') : s[k];
			same = ch == schemes[i][k];
		}
		if (same) {
			return true;
		}
	}
	return false;
}

//! `--catalog` as the engine gets it: a file path made absolute once, a URL as written.
static const char *
catalog_arg(const struct ctx *c)
{
	return c->catalog[0] != '\0' ? c->catalog : c->req->catalog;
}

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void
note_exit(struct ctx *c, int code)
{
	if (c->exit_code == 0 && code != 0) {
		c->exit_code = code;
	}
}

/*!
 * One engine invocation, recorded in `calls`. Returns the exit code to
 * report: the engine's, or 61 / 62 when it did not run to an end. With
 * @p elevated the engine is started through the elevation prompt; @p status
 * (optional) gets the raw status so the caller can tell a declined prompt.
 * @p out_doc (optional) gets the parsed stdout, owned by the `calls` record.
 */
static int
call_engine(struct ctx *c,
            const char *const *args,
            int n_args,
            bool changes_machine,
            bool elevated,
            enum cli_catalog_run_status *status,
            const cJSON **out_doc,
            cJSON **out_rec)
{
	struct cli_catalog_run r;
	memset(&r, 0, sizeof(r));
	r.exe = c->ops->engine;
	r.args = args;
	r.n_args = n_args;
	r.timeout_ms = cli_catalog_timeout_ms(c->req, changes_machine);
	r.capture_stdout = !elevated;
	// A read-only call may be ended. One that may be running an installer is
	// left alone, as dxr-get leaves a slow installer alone.
	r.kill_on_timeout = !changes_machine;

	enum cli_catalog_run_status st;
	if (elevated) {
		st = c->ops->run_elevated != NULL ? c->ops->run_elevated(c->ops->ud, &r) : CLI_CATALOG_RUN_UNSUPPORTED;
	} else {
		st = c->ops->run(c->ops->ud, &r);
	}
	int code;
	switch (st) {
	case CLI_CATALOG_RUN_OK: code = r.exit_code; break;
	case CLI_CATALOG_RUN_TIMEOUT: code = CLI_CATALOG_EXIT_TIMEOUT; break;
	case CLI_CATALOG_RUN_DECLINED:
	case CLI_CATALOG_RUN_NOT_AUTHORIZED: code = CLI_CATALOG_EXIT_NEEDS_ELEVATION; break;
	default: code = CLI_CATALOG_EXIT_SPAWN; break;
	}

	cJSON *rec = cJSON_CreateObject();
	cJSON *a = cJSON_AddArrayToObject(rec, "args");
	for (int i = 0; i < n_args; i++) {
		cJSON_AddItemToArray(a, cJSON_CreateString(args[i]));
	}
	cJSON_AddNumberToObject(rec, "exit", code);
	cJSON_AddStringToObject(rec, "message",
	                        st == CLI_CATALOG_RUN_DECLINED         ? "the elevation prompt was declined"
	                        : st == CLI_CATALOG_RUN_NOT_AUTHORIZED ? "elevation was not authorised"
	                                                               : cli_catalog_exit_message(code));
	cJSON_AddBoolToObject(rec, "elevated", elevated);
	cJSON *doc = r.out != NULL ? cJSON_Parse(r.out) : NULL;
	if (doc != NULL) {
		cJSON_AddItemToObject(rec, "output", doc);
	} else {
		cJSON_AddNullToObject(rec, "output");
	}
	free(r.out);
	cJSON_AddItemToArray(c->calls, rec);
	if (status != NULL) {
		*status = st;
	}
	if (out_doc != NULL) {
		*out_doc = doc;
	}
	if (out_rec != NULL) {
		*out_rec = rec;
	}
	return code;
}

//! Print the envelope (`--json`), free the run's state, and return its exit code.
static int
finish(struct ctx *c, const char *message, cJSON *extra_key_owner)
{
	const struct cli_catalog_request *req = c->req;
	if (req->json) {
		cJSON *root = cJSON_CreateObject();
		cJSON_AddNumberToObject(root, "schema", 1);
		cJSON_AddStringToObject(root, "verb", req->verb_name);
		cJSON_AddNumberToObject(root, "exit", c->exit_code);
		cJSON_AddStringToObject(root, "message",
		                        message != NULL ? message : cli_catalog_exit_message(c->exit_code));
		if (c->ops->engine != NULL) {
			cJSON_AddStringToObject(root, "engine", c->ops->engine);
		} else {
			cJSON_AddNullToObject(root, "engine");
		}
		cJSON_AddItemToObject(root, "calls", c->calls);
		c->calls = NULL;
		if (c->items != NULL) {
			cJSON_AddItemToObject(root, "items", c->items);
			c->items = NULL;
		}
		// The verb's own keys (`item`, `licences`), moved in.
		while (extra_key_owner != NULL && extra_key_owner->child != NULL) {
			cJSON *k = cJSON_DetachItemViaPointer(extra_key_owner, extra_key_owner->child);
			cJSON_AddItemToObject(root, k->string, k);
		}
		char *s = cJSON_Print(root);
		if (s != NULL) {
			fprintf(c->ops->out, "%s\n", s);
			cJSON_free(s);
		}
		cJSON_Delete(root);
	} else if (c->exit_code != 0 && message != NULL) {
		fprintf(c->ops->err, "%s\n", message);
	}
	(void)fflush(c->ops->out);
	cJSON_Delete(extra_key_owner);
	cJSON_Delete(c->calls);
	cJSON_Delete(c->items);
	cJSON_Delete(c->receipts);
	return c->exit_code;
}

/*
 *
 * list, outdated, show.
 *
 */

static bool
state_is_installed(const char *state)
{
	return state != NULL && strcmp(state, "not_installed") != 0;
}

/*!
 * The licence of an installed plug-in row, joined from the class's own
 * licence surface: its human cell in @p cell, and its object added to
 * @p licences (keyed by the catalog id) when that is given.
 */
static void
row_licence(struct ctx *c, const cJSON *row, cJSON *licences, char *cell, size_t cap)
{
	(void)snprintf(cell, cap, "-");
	const char *reg = jstr(row, "registered_id");
	const char *id = jstr(row, "id");
	if (c->ops->licence == NULL || reg == NULL || id == NULL || !state_is_installed(jstr(row, "state"))) {
		return;
	}
	char tmp[96];
	(void)snprintf(tmp, sizeof(tmp), "-");
	cJSON *lic = c->ops->licence(c->ops->ud, jstr(row, "class"), reg, tmp, sizeof(tmp));
	if (lic == NULL) {
		return;
	}
	(void)snprintf(cell, cap, "%s", tmp);
	if (licences != NULL) {
		cJSON_AddItemToObject(licences, id, lic);
	} else {
		cJSON_Delete(lic);
	}
}

static const cJSON *
find_row(const cJSON *rows, const char *want)
{
	const cJSON *x;
	cJSON_ArrayForEach(x, rows)
	{
		const char *id = jstr(x, "id");
		if (id != NULL && strcmp(id, want) == 0) {
			return x;
		}
	}
	cJSON_ArrayForEach(x, rows)
	{
		const cJSON *al;
		cJSON_ArrayForEach(al, cJSON_GetObjectItemCaseSensitive(x, "aliases"))
		{
			if (cJSON_IsString(al) && strcmp(al->valuestring, want) == 0) {
				return x;
			}
		}
	}
	return NULL;
}

static int
width_of(const cJSON *rows, const char *key, const char *head, int max)
{
	int w = (int)strlen(head);
	const cJSON *x;
	cJSON_ArrayForEach(x, rows)
	{
		const char *s = jstr(x, key);
		const int n = s != NULL ? (int)strlen(s) : 1;
		w = n > w ? n : w;
	}
	return w > max ? max : w;
}

static const char *
or_dash(const char *s)
{
	return s != NULL && s[0] != '\0' ? s : "-";
}

static void
print_rows(struct ctx *c, const cJSON *rows, cJSON *licences, const char *empty)
{
	FILE *f = c->ops->out;
	if (cJSON_GetArraySize(rows) == 0) {
		fprintf(f, "%s\n", empty);
		return;
	}
	const int w_id = width_of(rows, "id", "ID", 32);
	const int w_cls = width_of(rows, "class", "CLASS", 22);
	const int w_name = width_of(rows, "name", "NAME", 36);
	const int w_state = width_of(rows, "state", "STATE", 14);
	fprintf(f, "%-*s  %-*s  %-*s  %-10s  %-10s  %-*s  %s\n", w_id, "ID", w_cls, "CLASS", w_name, "NAME",
	        "INSTALLED", "AVAILABLE", w_state, "STATE", "LICENCE");
	const cJSON *x;
	cJSON_ArrayForEach(x, rows)
	{
		char cell[96];
		row_licence(c, x, licences, cell, sizeof(cell));
		fprintf(f, "%-*s  %-*s  %-*.*s  %-10s  %-10s  %-*s  %s\n", w_id, or_dash(jstr(x, "id")), w_cls,
		        or_dash(jstr(x, "class")), w_name, w_name, or_dash(jstr(x, "name")),
		        or_dash(jstr(x, "installed")), or_dash(jstr(x, "available")), w_state,
		        or_dash(jstr(x, "state")), cell);
	}
}

static void
print_receipts(struct ctx *c, const cJSON *rows)
{
	FILE *f = c->ops->out;
	if (cJSON_GetArraySize(rows) == 0) {
		fprintf(f,
		        "Nothing was installed through the catalog on this machine. Components installed by "
		        "their own installers have no receipt; 'catalog list' shows them.\n");
		return;
	}
	const int w_id = width_of(rows, "id", "ID", 32);
	const int w_cls = width_of(rows, "class", "CLASS", 22);
	fprintf(f, "%-*s  %-*s  %-10s  %-20s  %s\n", w_id, "ID", w_cls, "CLASS", "VERSION", "INSTALLED AT",
	        "UNINSTALL");
	const cJSON *x;
	cJSON_ArrayForEach(x, rows)
	{
		fprintf(f, "%-*s  %-*s  %-10s  %-20s  %s\n", w_id, or_dash(jstr(x, "id")), w_cls,
		        or_dash(jstr(x, "class")), or_dash(jstr(x, "version")), or_dash(jstr(x, "install_time")),
		        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(x, "can_uninstall")) ? "yes" : "no");
	}
}

static void
print_item(struct ctx *c, const cJSON *x, const char *lic_cell)
{
	FILE *f = c->ops->out;
	const cJSON *v;
	fprintf(f, "%s  (%s)\n", or_dash(jstr(x, "id")), or_dash(jstr(x, "name")));
	if (jstr(x, "summary") != NULL) {
		fprintf(f, "  %s\n", jstr(x, "summary"));
	}
	fprintf(f, "  class:        %s", or_dash(jstr(x, "class")));
	if (jstr(x, "registered_id") != NULL) {
		fprintf(f, " (registers as '%s')", jstr(x, "registered_id"));
	}
	fprintf(f, "\n  publisher:    %s (%s)\n", or_dash(jstr(x, "publisher")), or_dash(jstr(x, "tier")));
	fprintf(f, "  installed:    %s\n", or_dash(jstr(x, "installed")));
	fprintf(f, "  available:    %s\n", or_dash(jstr(x, "available")));
	fprintf(f, "  state:        %s%s\n", or_dash(jstr(x, "state")),
	        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(x, "receipt")) ? " (installed through the catalog)" : "");
	if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(x, "installable"))) {
		fprintf(f, "  installable:  no%s%s\n", jstr(x, "listing") != NULL ? "; get it from " : "",
		        jstr(x, "listing") != NULL ? jstr(x, "listing") : "");
	}
	if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(x, "compatible"))) {
		fprintf(f, "  compatible:   NO: %s\n", or_dash(jstr(x, "incompatible_reason")));
	}
	if (jstr(x, "detected") != NULL && strcmp(jstr(x, "detected"), "none") != 0) {
		fprintf(f, "  detected:     %s confidence: %s\n", jstr(x, "detected"), or_dash(jstr(x, "evidence")));
	}
	if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(x, "recommended"))) {
		fprintf(f, "  recommended:  yes (part of 'catalog install --default')\n");
	}
	v = cJSON_GetObjectItemCaseSensitive(x, "download");
	if (cJSON_IsNumber(v) && v->valuedouble > 0) {
		fprintf(f, "  download:     %.1f MB\n", v->valuedouble / (1024.0 * 1024.0));
	}
	const cJSON *p;
	cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(x, "prerequisites"))
	{
		const bool met = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p, "met"));
		fprintf(f, "  prerequisite: %s: %s%s%s\n", or_dash(jstr(p, "name")), met ? "present" : "MISSING",
		        !met && jstr(p, "info_url") != NULL ? "; " : "",
		        !met && jstr(p, "info_url") != NULL ? jstr(p, "info_url") : "");
		const cJSON *up = cJSON_GetObjectItemCaseSensitive(p, "update");
		if (cJSON_IsObject(up)) {
			fprintf(f, "                %s: %s installed, %s available (from the DisplayXR Dashboard)\n",
			        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(up, "incomplete"))
			            ? "its last update did not finish"
			            : "update",
			        or_dash(jstr(up, "installed")), or_dash(jstr(up, "available")));
		}
		if (jstr(p, "terms_url") != NULL) {
			fprintf(f, "                its licence: %s%s\n", jstr(p, "terms_url"),
			        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p, "terms_accepted"))
			            ? " (accepted on this machine)"
			            : " (installing it requires accepting it)");
		}
	}
	if (strcmp(lic_cell, "-") != 0) {
		fprintf(f, "  licence:      %s\n", lic_cell);
	}
}

static void
add_catalog_arg(const struct ctx *c, const char **args, int *n)
{
	if (catalog_arg(c) != NULL) {
		args[(*n)++] = "--catalog";
		args[(*n)++] = catalog_arg(c);
	}
}

/*!
 * `dxr-get <list|outdated> [--installed] --json`, into @p rows (the array
 * under @p key). Returns the engine's code; 63 when it exited 0 without the
 * document.
 */
static int
engine_rows(struct ctx *c, const char *engine_verb, bool installed, const char *key, const cJSON **rows)
{
	const char *args[MAX_ENGINE_ARGS];
	int n = 0;
	if (!installed) { // the receipts need no catalog
		add_catalog_arg(c, args, &n);
	}
	args[n++] = engine_verb;
	if (installed) {
		args[n++] = "--installed";
	}
	args[n++] = "--json";
	const cJSON *doc = NULL;
	int code = call_engine(c, args, n, false, false, NULL, &doc, NULL);
	*rows = cJSON_GetObjectItemCaseSensitive(doc, key);
	if (code == 0 && !cJSON_IsArray(*rows)) {
		code = CLI_CATALOG_EXIT_BAD_OUTPUT;
	}
	return code;
}

static int
do_list(struct ctx *c)
{
	const struct cli_catalog_request *req = c->req;
	const bool outdated = req->verb == CLI_CATALOG_VERB_OUTDATED;
	const char *key = req->installed ? "installed" : (outdated ? "outdated" : "items");
	const cJSON *rows = NULL;
	note_exit(c, engine_rows(c, outdated ? "outdated" : "list", req->installed, key, &rows));
	if (c->exit_code != 0) {
		return finish(c, cli_catalog_exit_message(c->exit_code), NULL);
	}
	cJSON *extra = cJSON_CreateObject();
	if (req->installed) {
		if (!req->json) {
			print_receipts(c, rows);
		}
		return finish(c, NULL, extra);
	}
	cJSON *licences = cJSON_AddObjectToObject(extra, "licences");
	if (req->json) {
		const cJSON *x;
		cJSON_ArrayForEach(x, rows)
		{
			char cell[96];
			row_licence(c, x, licences, cell, sizeof(cell));
		}
	} else {
		print_rows(c, rows, NULL,
		           outdated ? "Everything installed is at the catalog's version."
		                    : "The catalog lists no items.");
	}
	return finish(c, NULL, extra);
}

static int
do_show(struct ctx *c)
{
	const struct cli_catalog_request *req = c->req;
	const cJSON *rows = NULL;
	note_exit(c, engine_rows(c, "list", false, "items", &rows));
	if (c->exit_code != 0) {
		return finish(c, cli_catalog_exit_message(c->exit_code), NULL);
	}
	cJSON *extra = cJSON_CreateObject();
	const cJSON *row = find_row(rows, req->ids[0]);
	if (row == NULL) {
		char msg[200];
		(void)snprintf(msg, sizeof(msg), "%s: the catalog does not list it ('displayxr-cli catalog list')",
		               req->ids[0]);
		note_exit(c, CLI_CATALOG_EXIT_NOT_FETCHABLE);
		cJSON_AddNullToObject(extra, "item");
		return finish(c, msg, extra);
	}
	cJSON *licences = cJSON_CreateObject();
	char cell[96];
	row_licence(c, row, licences, cell, sizeof(cell));
	cJSON_AddItemToObject(extra, "item", cJSON_Duplicate(row, 1));
	cJSON_AddItemToObject(extra, "licences", licences);
	if (!req->json) {
		print_item(c, row, cell);
	}
	return finish(c, NULL, extra);
}

/*
 *
 * install, uninstall, update.
 *
 */

//! The class a receipt records for @p id, or NULL. The receipts are read once per run.
static const char *
receipt_class(struct ctx *c, const char *id)
{
	if (!c->receipts_read) {
		c->receipts_read = true;
		const char *args[] = {"list", "--installed", "--json"};
		struct cli_catalog_run r;
		memset(&r, 0, sizeof(r));
		r.exe = c->ops->engine;
		r.args = args;
		r.n_args = 3;
		r.timeout_ms = cli_catalog_timeout_ms(c->req, false);
		r.capture_stdout = true;
		r.kill_on_timeout = true;
		// Not recorded in `calls`: it is this CLI's lookup, not part of the answer.
		if (c->ops->run(c->ops->ud, &r) == CLI_CATALOG_RUN_OK && r.exit_code == 0 && r.out != NULL) {
			c->receipts = cJSON_Parse(r.out);
		}
		free(r.out);
	}
	const cJSON *x;
	cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(c->receipts, "installed"))
	{
		const char *rid = jstr(x, "id");
		if (rid != NULL && strcmp(rid, id) == 0) {
			return jstr(x, "class");
		}
	}
	return NULL;
}

static bool
may_elevate(const struct ctx *c)
{
	const struct cli_catalog_request *req = c->req;
	if (req->no_elevate) {
		return false;
	}
	if (req->elevate) {
		return true;
	}
	return !req->json && c->ops->is_interactive != NULL && c->ops->is_interactive(c->ops->ud);
}

//! The plan `install --json` printed, for a person.
static void
print_plan(struct ctx *c, const cJSON *plan)
{
	FILE *f = c->ops->out;
	const cJSON *a;
	cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(plan, "actions"))
	{
		const char *action = jstr(a, "action");
		// An external prerequisite's row carries the id of the item that needs it: it is
		// labelled by its own name ("LeiaSR Runtime"), never as the item.
		const char *kind = jstr(a, "kind");
		const bool external = kind != NULL && strcmp(kind, "external") == 0 && jstr(a, "component") != NULL;
		const char *name = external ? jstr(a, "component")
		                            : (jstr(a, "id") != NULL ? jstr(a, "id") : or_dash(jstr(a, "component")));
		const cJSON *dl = cJSON_GetObjectItemCaseSensitive(a, "download");
		const double mb = cJSON_IsNumber(dl) ? dl->valuedouble / (1024.0 * 1024.0) : 0.0;
		if (action == NULL || strcmp(action, "none") == 0) {
			fprintf(f, "  %s: %s is installed, nothing to do\n", name, or_dash(jstr(a, "installed")));
		} else if (strcmp(action, "skip") == 0) {
			fprintf(f, "  %s: skipped (%s)%s%s\n", name, or_dash(jstr(a, "state")),
			        jstr(a, "reason") != NULL ? ": " : "",
			        jstr(a, "reason") != NULL ? jstr(a, "reason") : "");
		} else if (jstr(a, "installed") != NULL) {
			fprintf(f, "  %s: %s %s -> %s (%.1f MB to download)\n", name, action, jstr(a, "installed"),
			        or_dash(jstr(a, "target")), mb);
		} else {
			fprintf(f, "  %s: %s %s (%.1f MB to download)\n", name, action, or_dash(jstr(a, "target")), mb);
		}
	}
	cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(plan, "prerequisites"))
	{
		if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(a, "met")) &&
		    cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(a, "installable"))) {
			fprintf(f, "  prerequisite MISSING: %s (needed by %s); DisplayXR does not install it: %s\n",
			        or_dash(jstr(a, "name")), or_dash(jstr(a, "for")), or_dash(jstr(a, "info_url")));
		}
		const char *act = jstr(a, "action");
		if (jstr(a, "terms_url") != NULL && act != NULL &&
		    (strcmp(act, "install") == 0 || strcmp(act, "update") == 0)) {
			if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(a, "needs_acceptance"))) {
				char req[300];
				dxr_terms_requires(req, sizeof(req), jstr(a, "for"), or_dash(jstr(a, "name")));
				fprintf(f, "  %s: %s\n", req, jstr(a, "terms_url"));
			} else {
				fprintf(f, "  %s: its licence is accepted (%s)\n", or_dash(jstr(a, "name")),
				        jstr(a, "terms_url"));
			}
		}
	}
	(void)fflush(f);
}

//! Why the runtime itself is not installed, replaced or updated from here (dxr-get.md § displayxr-cli catalog).
#define NOT_FROM_HERE                                                                                                  \
	"the runtime cannot be installed or updated from this CLI: dxr-get runs from the runtime's own directory, "    \
	"and the runtime installer does not replace a dxr-get.exe or displayxr-cli.exe that is running. Run the "      \
	"DisplayXR runtime installer or the bundle (https://github.com/DisplayXR/displayxr-runtime/releases)"

//! One item of an `install` / `uninstall` command, from the first engine call to its outcome.
struct change
{
	const char *id;   //!< NULL: `install --default`
	int code;         //!< its exit code so far
	bool elevated;    //!< the elevated engine run handled it
	bool reported;    //!< the elevated run's log held a `result:` line for it
	const cJSON *doc; //!< install: its plan. uninstall: its result object. Owned by a `calls` record
	char cls[64];     //!< uninstall: the class its receipt recorded, read before the item is removed
	char msg[600];    //!< a message decided on the way; empty: the default for `code`
	cJSON *changed;   //!< the ids the engine would install or remove
};

static const char *
change_label(const struct change *ch)
{
	return ch->id != NULL ? ch->id : "the default set";
}

/*!
 * What the engine said about item @p i of @p n. One item: the document is
 * the answer and @p overall its code. Several: `{"exit","items":[...]}`,
 * one entry per item in the order given; the entry's `exit` is the item's
 * code, and for `install` its `plan` is the document.
 */
static const cJSON *
item_answer(const cJSON *out, int n, int i, bool install, int overall, int *code)
{
	*code = overall;
	if (n <= 1) {
		return out;
	}
	const cJSON *entry = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(out, "items"), i);
	const cJSON *e = cJSON_GetObjectItemCaseSensitive(entry, "exit");
	if (entry == NULL || !cJSON_IsNumber(e)) {
		return NULL; // no per-item answer (offline, or the call did not end): the overall code stands
	}
	*code = e->valueint;
	return install ? cJSON_GetObjectItemCaseSensitive(entry, "plan") : entry;
}

//! The engine may be started elevated: it is signed by a first-party signer (cli_catalog_engine_trusted).
static bool
engine_trusted(struct ctx *c, char *why, size_t cap)
{
	const struct cli_catalog_ops *ops = c->ops;
	if (ops->engine_owner_trusted != NULL) {
		return ops->engine_owner_trusted(ops->ud, ops->engine, why, cap);
	}
	if (ops->signer == NULL) {
		(void)snprintf(why, cap, "the signature of dxr-get.exe cannot be checked here");
		return false;
	}
	char engine_cn[256] = {0}, self_cn[256] = {0};
	const bool engine_signed = ops->signer(ops->ud, ops->engine, engine_cn, sizeof(engine_cn));
	const bool self_signed = ops->signer(ops->ud, NULL, self_cn, sizeof(self_cn));
	return cli_catalog_engine_trusted(engine_signed, engine_cn, self_signed, self_cn, why, cap);
}

/*!
 * The elevated engine's log: relay its text to the person (not with
 * `--json`, where it is the call record's `log`), and take each item's exit
 * code from its `result:` line. Every line is read, however long the log:
 * only what is shown to a person is bounded.
 */
static void
read_engine_log(struct ctx *c, const char *text, struct change *need[], int n_need)
{
	if (text == NULL) {
		return;
	}
	int shown = 0;
	for (const char *p = text; *p != '\0';) {
		const char *nl = strchr(p, '\n');
		size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
		char line[1024];
		const size_t take = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
		memcpy(line, p, take);
		line[take] = '\0';
		if (take > 0 && line[take - 1] == '\r') {
			line[take - 1] = '\0';
		}
		char id[256];
		int code = 0;
		if (cli_catalog_parse_result_line(line, id, sizeof(id), &code)) {
			for (int i = 0; i < n_need; i++) {
				if (need[i]->id != NULL && strcmp(need[i]->id, id) == 0) {
					need[i]->code = code;
					need[i]->reported = true;
				}
			}
		} else if (!c->req->json && !c->ops->elevated_output_shown && line[0] != '\0') {
			if (shown < MAX_LOG_LINES) {
				fprintf(c->ops->err, "  dxr-get: %s\n", line);
			} else if (shown == MAX_LOG_LINES) {
				fprintf(c->ops->err, "  dxr-get: (more lines not shown)\n");
			}
			shown++;
		}
		p += len + (nl != NULL ? 1 : 0);
	}
	(void)fflush(c->ops->err);
}

//! Record one item's outcome in `items`, and say it.
static void
emit_change(struct ctx *c, struct change *ch, bool install)
{
	const struct cli_catalog_request *req = c->req;
	FILE *out = c->ops->out, *err = c->ops->err;
	const char *label = change_label(ch);
	const int code = ch->code;
	// 45: installed, only the evidence of the acceptance is missing -- it did change.
	const bool did_change = (code == 0 || (install && code == CLI_CATALOG_EXIT_TERMS_NOT_RECORDED)) &&
	                        cJSON_GetArraySize(ch->changed) > 0;
	// The item was current and only a missing prerequisite was installed
	// (dxr-get `prerequisites_only`): said as such, never "nothing to do".
	const bool prereqs_only = install && (code == 0 || code == CLI_CATALOG_EXIT_TERMS_NOT_RECORDED) &&
	                          cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ch->doc, "prerequisites_only"));
	char prereq_names[400] = {0};
	if (prereqs_only) {
		const cJSON *q;
		cJSON_ArrayForEach(q, cJSON_GetObjectItemCaseSensitive(ch->doc, "prerequisites"))
		{
			const char *act = jstr(q, "action");
			if (jstr(q, "name") != NULL && act != NULL && strcmp(act, "install") == 0) {
				const size_t l = strlen(prereq_names);
				(void)snprintf(prereq_names + l, sizeof(prereq_names) - l, "%s%s", l > 0 ? ", " : "",
				               jstr(q, "name"));
			}
		}
	}

	if (ch->msg[0] == '\0' && prereqs_only && code == 0) {
		(void)snprintf(ch->msg, sizeof(ch->msg),
		               "%s: already at the catalog's version; installed its prerequisite %s", label,
		               prereq_names[0] ? prereq_names : "(see the plan)");
	}
	if (ch->msg[0] == '\0') {
		if (code != 0) {
			const char *detail = ch->elevated ? NULL : jstr(ch->doc, install ? "gate_reason" : "detail");
			(void)snprintf(ch->msg, sizeof(ch->msg), "%s: %s%s%s", label, cli_catalog_exit_message(code),
			               detail != NULL ? ": " : "", detail != NULL ? detail : "");
		} else if (!install) {
			(void)snprintf(ch->msg, sizeof(ch->msg), "%s: uninstalled", label);
		} else if (did_change) {
			(void)snprintf(ch->msg, sizeof(ch->msg), "%s: installed", label);
		} else {
			(void)snprintf(ch->msg, sizeof(ch->msg), "%s: nothing to do, already at the catalog's version",
			               label);
		}
	}

	cJSON *item = cJSON_CreateObject();
	if (ch->id != NULL) {
		cJSON_AddStringToObject(item, "id", ch->id);
	} else {
		cJSON_AddNullToObject(item, "id");
	}
	cJSON_AddStringToObject(item, "action", install ? "install" : "uninstall");
	cJSON_AddNumberToObject(item, "exit", code);
	cJSON_AddStringToObject(item, "message", ch->msg);
	cJSON_AddBoolToObject(item, "elevated", ch->elevated);
	if (prereqs_only) {
		cJSON_AddBoolToObject(item, "prerequisites_only", true);
	}
	cJSON *expect = cJSON_AddArrayToObject(item, "expect");
	if (!req->json) {
		fprintf(code == 0 ? out : err, "%s\n", ch->msg);
	}
	if (did_change) {
		const cJSON *x;
		cJSON_ArrayForEach(x, ch->changed)
		{
			const char *cid = x->valuestring;
			const char *cls = install ? receipt_class(c, cid) : (ch->cls[0] != '\0' ? ch->cls : NULL);
			const char *note = cli_catalog_expectation(cls);
			if (note == NULL) {
				continue;
			}
			cJSON *e = cJSON_CreateObject();
			cJSON_AddStringToObject(e, "id", cid);
			cJSON_AddStringToObject(e, "class", cls);
			cJSON_AddStringToObject(e, "note", note);
			cJSON_AddItemToArray(expect, e);
			if (!req->json) {
				fprintf(out, "  %s: %s\n", cid, note);
			}
		}
		cJSON_AddItemToObject(item, "changed", ch->changed);
	} else {
		cJSON_AddArrayToObject(item, "changed");
		cJSON_Delete(ch->changed);
	}
	ch->changed = NULL;
	cJSON_AddItemToArray(c->items, item);
	note_exit(c, code);
	(void)fflush(out);
}

/*
 *
 * Third-party licence acceptance (dxr-get.md § Third-party licence acceptance).
 *
 */

static bool
same_nocase(const char *a, const char *b)
{
	for (; *a != '\0' && *b != '\0'; a++, b++) {
		const char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
		const char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
		if (x != y) {
			return false;
		}
	}
	return *a == *b;
}

//! `<name>=<sha>` is already among this run's acceptances.
static bool
accepted_here(const struct ctx *c, const char *name, const char *sha)
{
	char want[200];
	(void)snprintf(want, sizeof(want), "%s=%s", name, sha);
	for (int i = 0; i < c->n_accept; i++) {
		if (same_nocase(c->accept[i], want)) {
			return true;
		}
	}
	return false;
}

bool
cli_catalog_terms_text(const struct cJSON *doc, const char *want_sha, char **text, size_t *len, char *why, size_t cap)
{
	*text = NULL;
	*len = 0;
	if (cap > 0) {
		why[0] = '\0';
	}
	// Unverified (not fetched, or another text): no reason of ours, the engine's exit code says it.
	if (doc == NULL || !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc, "verified"))) {
		return false;
	}
	const char *got = jstr(doc, "sha256");
	if (want_sha == NULL || got == NULL || !same_nocase(got, want_sha)) {
		(void)snprintf(why, cap, "%s", "the text is not the one the plan names");
		return false;
	}
	// The exact bytes, hashed HERE: what is shown is what the accepted hash is of.
	uint8_t *bytes = NULL;
	size_t n = 0;
	if (!dxr_base64_decode(jstr(doc, "bytes_base64"), &bytes, &n)) {
		const char *e = jstr(doc, "display_error");
		(void)snprintf(why, cap, "%s", e != NULL ? e : "the engine gave no text");
		return false;
	}
	uint8_t d[32];
	char hex[65];
	u_sha256(bytes, n, d);
	for (int i = 0; i < 32; i++) {
		(void)snprintf(hex + 2 * i, 3, "%02x", d[i]);
	}
	if (!same_nocase(hex, want_sha)) {
		free(bytes);
		(void)snprintf(why, cap, "%s", "the text given does not hash to the one the plan names");
		return false;
	}
	// Decoded here with the same strict rules as the engine, and only as the encoding it declared.
	char dwhy[160];
	const enum dxr_terms_encoding found = dxr_terms_decode(bytes, n, text, len, dwhy, sizeof(dwhy));
	free(bytes);
	if (found == DXR_TERMS_ENC_NONE) {
		(void)snprintf(why, cap, "%s", dwhy);
		return false;
	}
	if (found != dxr_terms_encoding_parse(jstr(doc, "encoding"))) {
		free(*text);
		*text = NULL;
		*len = 0;
		(void)snprintf(why, cap, "%s", "the text is not in the encoding the engine names");
		return false;
	}
	return true;
}

//! A person can be asked: a terminal, no `--json`, and a way to read their answer.
static bool
may_ask(const struct ctx *c)
{
	return !c->req->json && c->ops->read_line != NULL && c->ops->is_interactive != NULL &&
	       c->ops->is_interactive(c->ops->ud);
}

/*!
 * Show the licence of prerequisite @p name and ask whether it is accepted.
 * The text is the engine's (`dxr-get terms <name> --json`), which fetched it
 * and checked it against the hash the catalog names; it must also be the text
 * of @p sha, the hash the plan names. True only when the person typed
 * "I agree". Anything else, including an empty line or the end of input, is
 * a refusal: nothing is ever accepted on anyone's behalf.
 */
static bool
ask_licence(struct ctx *c, const char *who, const char *name, const char *url, const char *sha)
{
	FILE *err = c->ops->err;
	const char *args[8];
	int n = 0;
	add_catalog_arg(c, args, &n);
	args[n++] = "terms";
	args[n++] = name;
	args[n++] = "--json";
	const cJSON *doc = NULL;
	const int code = call_engine(c, args, n, false, false, NULL, &doc, NULL);
	char req[300];
	dxr_terms_requires(req, sizeof(req), who, name);
	fprintf(err, "\n%s before it is installed.\n  %s\n", req, url);
	char *text = NULL, why[200] = {0};
	size_t text_len = 0;
	const bool shown = cli_catalog_terms_text(doc, sha, &text, &text_len, why, sizeof(why));
	if (code != 0 || !shown) {
		free(text);
		fprintf(err,
		        "Its text cannot be shown here exactly as it is (%s). It is not accepted, and what needs it "
		        "is not installed. Read it at the address above.\n",
		        why[0] != '\0' ? why : cli_catalog_exit_message(code));
		(void)fflush(err);
		return false;
	}
	fprintf(err, "----- %s licence (sha256 %s) -----\n", name, sha);
	(void)fflush(err);
	if (c->ops->write_text != NULL) {
		c->ops->write_text(c->ops->ud, err, text, text_len);
	} else {
		(void)fwrite(text, 1, text_len, err);
	}
	fprintf(err, "%s----- end of the %s licence -----\n", text_len > 0 && text[text_len - 1] == '\n' ? "" : "\n",
	        name);
	free(text);
	c->prompted = true;
	fprintf(err, "Type 'I agree' to accept the %s licence (anything else declines): ", name);
	(void)fflush(err);
	char line[128];
	if (!c->ops->read_line(c->ops->ud, line, sizeof(line))) {
		fprintf(err, "\n");
		return false;
	}
	// Surrounding blanks are forgiven, nothing else.
	char *a = line;
	while (*a == ' ' || *a == '\t') {
		a++;
	}
	size_t len = strlen(a);
	while (len > 0 && (a[len - 1] == ' ' || a[len - 1] == '\t')) {
		a[--len] = '\0';
	}
	const bool yes = same_nocase(a, "I agree");
	fprintf(err, "%s\n", yes ? "Accepted." : "Not accepted: what needs it is not installed.");
	(void)fflush(err);
	return yes;
}

/*!
 * The prerequisites of @p plan whose licence is not accepted, asked about
 * one by one (each once per run). Returns how many were newly accepted.
 */
static int
ask_plan_licences(struct ctx *c, const cJSON *plan, char asked[][200], int *n_asked, int max_asked)
{
	int got = 0;
	const cJSON *q;
	cJSON_ArrayForEach(q, cJSON_GetObjectItemCaseSensitive(plan, "prerequisites"))
	{
		const char *name = jstr(q, "name"), *url = jstr(q, "terms_url"), *sha = jstr(q, "terms_sha256");
		if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(q, "needs_acceptance")) || name == NULL ||
		    url == NULL || sha == NULL || accepted_here(c, name, sha)) {
			continue;
		}
		char key[200];
		(void)snprintf(key, sizeof(key), "%s=%s", name, sha);
		bool seen = false;
		for (int i = 0; i < *n_asked; i++) {
			seen = seen || strcmp(asked[i], key) == 0;
		}
		if (seen || *n_asked >= max_asked) {
			continue;
		}
		(void)snprintf(asked[(*n_asked)++], 200, "%s", key);
		if (ask_licence(c, jstr(q, "for"), name, url, sha) && c->n_accept < CLI_CATALOG_MAX_ACCEPT) {
			(void)snprintf(c->accept[c->n_accept], sizeof(c->accept[0]), "%s", key);
			c->accept_ptr[c->n_accept] = c->accept[c->n_accept];
			c->n_accept++;
			got++;
		}
	}
	return got;
}

//! An item refused for a licence that is not accepted: which, and how to accept it.
static void
acceptance_message(struct change *ch, const char *label, bool asked_here)
{
	size_t n = (size_t)snprintf(ch->msg, sizeof(ch->msg), "%s: nothing was installed", label);
	const cJSON *q;
	cJSON_ArrayForEach(q, cJSON_GetObjectItemCaseSensitive(ch->doc, "prerequisites"))
	{
		const char *name = jstr(q, "name"), *url = jstr(q, "terms_url");
		if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(q, "needs_acceptance")) || name == NULL ||
		    n >= sizeof(ch->msg)) {
			continue;
		}
		// "leia-sr requires accepting LeiaSR Runtime's licence": the item, then whose licence.
		char req[300];
		dxr_terms_requires(req, sizeof(req), jstr(q, "for") != NULL ? jstr(q, "for") : label, name);
		// Asked at this terminal and declined: "run this at a terminal" would be advice they just took.
		n += (size_t)snprintf(ch->msg + n, sizeof(ch->msg) - n,
		                      ". %s (%s), and it was not accepted; %s, or read it with dxr-get terms \"%s\", "
		                      "which then prints the --accept-license value for exactly that text",
		                      req, url != NULL ? url : "-",
		                      asked_here ? "to accept it later, run the same command again and type 'I agree'"
		                                 : "run this at a terminal to read it and type 'I agree'",
		                      name);
	}
	if (n < sizeof(ch->msg) && strstr(ch->msg, "requires accepting") == NULL) {
		(void)snprintf(ch->msg + n, sizeof(ch->msg) - n, ": %s", cli_catalog_exit_message(44));
	}
}

/*!
 * `install` or `uninstall` of @p n_ids items (none: `install --default`)
 * through the engine: ONE call with this process's rights, and when some
 * items need nothing but elevation, ONE elevated call for all of them.
 */
static void
change_items(struct ctx *c, const char *engine_verb, const char *const *ids, int n_ids)
{
	const struct cli_catalog_request *req = c->req;
	const bool install = strcmp(engine_verb, "install") == 0;
	// The runtime is never installed or replaced from here (NOT_FROM_HERE).
	const bool no_runtime = install;
	const int n = n_ids > 0 ? n_ids : 1;
	FILE *out = c->ops->out, *err = c->ops->err;
	static struct change ch[CLI_CATALOG_MAX_IDS];
	memset(ch, 0, sizeof(ch));

	for (int i = 0; i < n; i++) {
		ch[i].id = n_ids > 0 ? ids[i] : NULL;
		ch[i].changed = cJSON_CreateArray();
		if (!install) {
			// A receipt is gone once its item is removed: read the class first.
			const char *cls = receipt_class(c, ch[i].id);
			(void)snprintf(ch[i].cls, sizeof(ch[i].cls), "%s", cls != NULL ? cls : "");
		}
	}

	// First with this process's rights. The engine answers everything that
	// elevation cannot fix before it asks for elevation (dxr-get.md), so 50
	// means an elevated run is all that is missing -- and an already elevated
	// terminal simply does the work here.
	const char *args[MAX_ENGINE_ARGS];
	struct cli_catalog_request for_engine = *req;
	for_engine.catalog = catalog_arg(c); // a file path, made absolute: the elevated run starts elsewhere
	for_engine.accepted_by = c->user[0] != '\0' ? c->user : NULL;
	const cJSON *answer = NULL;
	int overall = 0, na = 0;
	static char asked[CLI_CATALOG_MAX_ACCEPT * 2][200];
	int n_asked = 0;
	for (int round = 0;; round++) {
		for (int i = 0; i < c->n_accept; i++) {
			c->accept_ptr[i] = c->accept[i];
			for_engine.accept[i] = c->accept[i];
		}
		for_engine.n_accept = c->n_accept;
		na = cli_catalog_engine_args(&for_engine, engine_verb, ids, n_ids, no_runtime, true, NULL, args,
		                             MAX_ENGINE_ARGS);
		overall = call_engine(c, args, na, true, false, NULL, &answer, NULL);
		// A prerequisite's licence that is not accepted: a person at the terminal
		// reads it and is asked (never on their behalf), then the same command is
		// planned again with what they accepted. One round of questions.
		if (!install || round > 0 || !may_ask(c)) {
			break;
		}
		int got = 0;
		for (int i = 0; i < n; i++) {
			int code = 0;
			const cJSON *doc = item_answer(answer, n, i, install, overall, &code);
			got += ask_plan_licences(c, doc, asked, &n_asked, (int)ARRAY_SIZE(asked));
		}
		if (got == 0) {
			break;
		}
	}

	// A person at this terminal was shown a licence (and declined it, where it still stops an item).
	const bool asked_any = c->prompted;
	struct change *need[CLI_CATALOG_MAX_IDS];
	int n_need = 0;
	for (int i = 0; i < n; i++) {
		struct change *x = &ch[i];
		const char *label = change_label(x);
		x->doc = item_answer(answer, n, i, install, overall, &x->code);
		if (x->code == 0 && x->doc == NULL) {
			// Exit 0 without the document that says what was done: not a success
			// this CLI can vouch for (dxr-get.md: exit 63).
			x->code = CLI_CATALOG_EXIT_BAD_OUTPUT;
			(void)snprintf(x->msg, sizeof(x->msg),
			               "%s: %s: it exited 0 without saying what it did. Check with "
			               "'displayxr-cli catalog list'",
			               label, cli_catalog_exit_message(x->code));
		}
		if (install) {
			const cJSON *a;
			cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(x->doc, "actions"))
			{
				const char *action = jstr(a, "action");
				const char *kind = jstr(a, "kind");
				if (jstr(a, "id") != NULL && action != NULL &&
				    (kind == NULL || strcmp(kind, "item") == 0) &&
				    (strcmp(action, "install") == 0 || strcmp(action, "upgrade") == 0 ||
				     strcmp(action, "reinstall") == 0)) {
					cJSON_AddItemToArray(x->changed, cJSON_CreateString(jstr(a, "id")));
				}
			}
			if (!req->json && cJSON_GetObjectItemCaseSensitive(x->doc, "actions") != NULL) {
				fprintf(out, "%s:\n", label);
				print_plan(c, x->doc);
			}
		} else {
			cJSON_AddItemToArray(x->changed, cJSON_CreateString(x->id));
		}

		const cJSON *gate = cJSON_GetObjectItemCaseSensitive(x->doc, "gate");
		if (x->code == CLI_CATALOG_EXIT_NEEDS_ELEVATION) {
			if (install && cJSON_IsNumber(gate) && gate->valueint == CLI_CATALOG_EXIT_NOT_FETCHABLE) {
				// The engine checks for elevation before it reports this; an
				// elevated run would only return 40 after a consent prompt.
				x->code = CLI_CATALOG_EXIT_NOT_FETCHABLE;
			} else {
				need[n_need++] = x;
			}
		} else if (x->code == CLI_CATALOG_EXIT_TIMEOUT) {
			(void)snprintf(x->msg, sizeof(x->msg),
			               "%s: %s. It was not ended: an installer may still be running", label,
			               cli_catalog_exit_message(x->code));
		} else if (x->code == CLI_CATALOG_EXIT_NEEDS_ACCEPTANCE && install) {
			acceptance_message(x, label, asked_any);
		} else if (x->code == CLI_CATALOG_EXIT_INCOMPATIBLE && install) {
			const char *why = jstr(x->doc, "gate_reason");
			(void)snprintf(x->msg, sizeof(x->msg),
			               "%s: %s%s%s. If it needs a newer runtime, update the runtime first, with its "
			               "installer or the bundle",
			               label, cli_catalog_exit_message(x->code), why != NULL ? ": " : "",
			               why != NULL ? why : "");
		}
	}

	char why[400];
	char token[64] = {0}; // the log channel's token; empty: no channel
	bool start = false;   // an elevated run is to be made
	if (n_need > 0 && !may_elevate(c)) {
		for (int i = 0; i < n_need; i++) {
			(void)snprintf(need[i]->msg, sizeof(need[i]->msg),
			               "%s: %s. Run this from an elevated terminal%s.", change_label(need[i]),
			               cli_catalog_exit_message(need[i]->code),
			               req->no_elevate ? "" : ", or add --elevate to be asked for consent");
		}
	} else if (n_need > 0 && !req->allow_unsigned_engine && !engine_trusted(c, why, sizeof(why))) {
		// Checked before every elevated start, and only then: an unsigned
		// engine may still be run with the rights this process already has.
		for (int i = 0; i < n_need; i++) {
			need[i]->code = CLI_CATALOG_EXIT_ENGINE_UNTRUSTED;
			(void)snprintf(need[i]->msg, sizeof(need[i]->msg),
			               "%s: not started elevated: %s. For a development build only: "
			               "--allow-unsigned-engine",
			               change_label(need[i]), why);
		}
	} else if (n_need > 0) {
		// What the elevated engine says comes back through a pipe this process
		// creates and the engine connects to by token: an elevated child's
		// output cannot be read, and the engine is handed no path to write to.
		const bool have_log = c->ops->log_open != NULL && c->ops->log_take != NULL &&
		                      c->ops->log_open(c->ops->ud, token, sizeof(token));
		if (!have_log) {
			token[0] = '\0';
		}
		start = have_log || n_need == 1; // one item: its exit code is the whole answer
		if (!start) {
			// The engine's exit code is only the FIRST failure. Without the
			// channel, the outcome of each item could only be guessed.
			for (int i = 0; i < n_need; i++) {
				need[i]->code = CLI_CATALOG_EXIT_SPAWN;
				(void)snprintf(need[i]->msg, sizeof(need[i]->msg),
				               "%s: not started elevated: the channel dxr-get reports each item's "
				               "result through could not be opened. Nothing was changed. Run the items "
				               "one at a time, or from an elevated terminal",
				               change_label(need[i]));
			}
		}
	}
	if (start) {
		if (!req->json) {
			fprintf(err, "Asking for elevation to run dxr-get (one consent prompt for %d item%s). %s\n",
			        n_need, n_need == 1 ? "" : "s",
			        c->ops->elevated_output_shown ? "Its progress follows here."
			                                      : "Its own window shows the progress.");
			(void)fflush(err);
		}
		const char *need_ids[CLI_CATALOG_MAX_IDS];
		int n_need_ids = 0;
		for (int i = 0; i < n_need; i++) {
			if (need[i]->id != NULL) {
				need_ids[n_need_ids++] = need[i]->id;
			}
		}
		// The same command for those items, without --json.
		na = cli_catalog_engine_args(&for_engine, engine_verb, need_ids, n_need_ids, no_runtime, false,
		                             token[0] != '\0' ? token : NULL, args, MAX_ENGINE_ARGS);
		enum cli_catalog_run_status st = CLI_CATALOG_RUN_OK;
		cJSON *rec = NULL;
		const int code = call_engine(c, args, na, true, true, &st, NULL, &rec);
		char *text = token[0] != '\0' ? c->ops->log_take(c->ops->ud, token) : NULL;
		if (text != NULL) {
			cJSON_AddStringToObject(rec, "log", text);
		} else {
			cJSON_AddNullToObject(rec, "log");
		}
		for (int i = 0; i < n_need; i++) {
			struct change *x = need[i];
			x->code = code;
			x->elevated = st == CLI_CATALOG_RUN_OK;
			const char *hint = c->ops->elevation_hint;
			if (st == CLI_CATALOG_RUN_DECLINED) {
				(void)snprintf(x->msg, sizeof(x->msg),
				               "%s: the elevation prompt was declined; nothing was changed%s%s",
				               change_label(x), hint != NULL ? ". " : "", hint != NULL ? hint : "");
			} else if (st == CLI_CATALOG_RUN_NOT_AUTHORIZED) {
				(void)snprintf(
				    x->msg, sizeof(x->msg),
				    "%s: elevation was not authorised, or authentication failed; nothing was "
				    "changed%s%s",
				    change_label(x), hint != NULL ? ". " : "", hint != NULL ? hint : "");
			} else if (st == CLI_CATALOG_RUN_UNSUPPORTED) {
				(void)snprintf(
				    x->msg, sizeof(x->msg),
				    "%s: no elevated start is available here (no pkexec). Nothing was changed. "
				    "Run the same command as root, for example with sudo",
				    change_label(x));
			} else if (st == CLI_CATALOG_RUN_TIMEOUT) {
				(void)snprintf(x->msg, sizeof(x->msg),
				               "%s: %s. It was not ended: an installer may still be running",
				               change_label(x), cli_catalog_exit_message(code));
			} else if (code == CLI_CATALOG_EXIT_NEEDS_ACCEPTANCE && install && n_need == 1) {
				acceptance_message(x, change_label(x), asked_any);
			}
		}
		// Several items: the exit code is the first failure, and each item's
		// own code is its `result:` line in the log.
		read_engine_log(c, st == CLI_CATALOG_RUN_OK ? text : NULL, need, n_need);
		free(text);
		for (int i = 0; st == CLI_CATALOG_RUN_OK && n_need > 1 && code != 0 && i < n_need; i++) {
			struct change *x = need[i];
			if (x->reported) {
				continue;
			}
			// The run failed somewhere and said nothing about this item (exit 0
			// would have meant every item succeeded). Its outcome is not known,
			// and is not made up from another item's code.
			x->code = CLI_CATALOG_EXIT_BAD_OUTPUT;
			(void)snprintf(x->msg, sizeof(x->msg),
			               "%s: dxr-get ended with %d (%s) and reported no result for this item. It may "
			               "or may not have been %s: check with 'displayxr-cli catalog list'",
			               change_label(x), code, cli_catalog_exit_message(code),
			               install ? "installed" : "removed");
		}
	}

	// The receipts this run read earlier do not know what was just installed.
	if (install) {
		cJSON_Delete(c->receipts);
		c->receipts = NULL;
		c->receipts_read = false;
	}
	for (int i = 0; i < n; i++) {
		emit_change(c, &ch[i], install);
	}
}

//! Record an outcome that needed no engine call (`update` of an item that is current, unknown, ...).
static void
note_item(struct ctx *c, const char *id, int code, const char *text)
{
	char msg[700];
	(void)snprintf(msg, sizeof(msg), "%s: %s", id, text);
	cJSON *item = cJSON_CreateObject();
	cJSON_AddStringToObject(item, "id", id);
	cJSON_AddStringToObject(item, "action", "none");
	cJSON_AddNumberToObject(item, "exit", code);
	cJSON_AddStringToObject(item, "message", msg);
	cJSON_AddBoolToObject(item, "elevated", false);
	cJSON_AddArrayToObject(item, "expect");
	cJSON_AddArrayToObject(item, "changed");
	cJSON_AddItemToArray(c->items, item);
	if (!c->req->json) {
		fprintf(code == 0 ? c->ops->out : c->ops->err, "%s\n", msg);
	}
	note_exit(c, code);
}

//! `runtime`, the name the runtime answers to with either schema (dxr-get.md § Commands).
static bool
names_runtime(const char *id)
{
	return strcmp(id, "runtime") == 0;
}

static bool
row_is_runtime(const cJSON *row)
{
	const char *cls = jstr(row, "class");
	return cls != NULL && strcmp(cls, "runtime") == 0;
}

static int
do_install(struct ctx *c)
{
	const struct cli_catalog_request *req = c->req;
	if (req->use_default) {
		change_items(c, "install", NULL, 0);
		return finish(c, NULL, NULL);
	}
	const char *ids[CLI_CATALOG_MAX_IDS];
	int n = 0;
	for (int i = 0; i < req->n_ids; i++) {
		if (names_runtime(req->ids[i])) {
			note_item(c, req->ids[i], CLI_CATALOG_EXIT_NOT_FROM_HERE, NOT_FROM_HERE);
		} else {
			ids[n++] = req->ids[i];
		}
	}
	if (n > 0) {
		change_items(c, "install", ids, n);
	}
	return finish(c, NULL, NULL);
}

static int
do_uninstall(struct ctx *c)
{
	change_items(c, "uninstall", c->req->ids, c->req->n_ids);
	return finish(c, NULL, NULL);
}

static int
do_update(struct ctx *c)
{
	const struct cli_catalog_request *req = c->req;
	// `update` is `install` for what `outdated` reports.
	const cJSON *rows = NULL;
	note_exit(c, engine_rows(c, "outdated", false, "outdated", &rows));
	if (c->exit_code != 0) {
		return finish(c, cli_catalog_exit_message(c->exit_code), NULL);
	}
	const char *ids[CLI_CATALOG_MAX_IDS];
	int n = 0;

	if (req->all) {
		int seen = 0;
		const cJSON *x;
		cJSON_ArrayForEach(x, rows)
		{
			const char *id = jstr(x, "id");
			if (id == NULL) {
				continue;
			}
			seen++;
			if (row_is_runtime(x)) {
				// Reported, not an error: --all means "what can be updated from here".
				note_item(
				    c, id, 0,
				    "a newer runtime is available. It is not updated from this CLI: run the DisplayXR "
				    "runtime installer or the bundle");
			} else if (cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(x, "installable"))) {
				note_item(c, id, 0,
				          "a newer version exists, but the catalog has no build to install here");
			} else if (n < CLI_CATALOG_MAX_IDS) {
				ids[n++] = id;
			} else {
				// One engine call takes this many items. Said, not dropped.
				note_item(c, id, 0,
				          "not updated in this run: one run updates at most 32 items. Run "
				          "'displayxr-cli catalog update --all' again for the rest");
			}
		}
		if (seen == 0 && !req->json) {
			fprintf(c->ops->out, "Everything installed is at the catalog's version.\n");
		}
	} else {
		const cJSON *all_rows = NULL; // `list --json`, only when a named item is not outdated
		bool listed = false;
		for (int i = 0; i < req->n_ids; i++) {
			const char *want = req->ids[i];
			const cJSON *row = find_row(rows, want);
			if (names_runtime(want) || (row != NULL && row_is_runtime(row))) {
				note_item(c, want, CLI_CATALOG_EXIT_NOT_FROM_HERE, NOT_FROM_HERE);
				continue;
			}
			if (row != NULL) {
				ids[n++] = jstr(row, "id");
				continue;
			}
			if (!listed) {
				listed = true;
				if (engine_rows(c, "list", false, "items", &all_rows) != 0) {
					all_rows = NULL;
				}
			}
			const cJSON *any = find_row(all_rows, want);
			if (all_rows == NULL) {
				note_item(c, want, 0, "'outdated' does not report it; nothing to do");
			} else if (any == NULL) {
				note_item(c, want, CLI_CATALOG_EXIT_NOT_FETCHABLE,
				          "the catalog does not list it ('displayxr-cli catalog list')");
			} else if (!state_is_installed(jstr(any, "state"))) {
				note_item(c, want, CLI_CATALOG_EXIT_NOT_INSTALLED,
				          "it is not installed; 'displayxr-cli catalog install' installs it");
			} else {
				note_item(c, want, 0, "already at the catalog's version; nothing to do");
			}
		}
	}
	// One engine call for everything that is to be updated.
	if (n > 0) {
		change_items(c, "install", ids, n);
	}
	return finish(c, NULL, NULL);
}

/*
 *
 * Entry points.
 *
 */

int
cli_catalog_execute(const struct cli_catalog_ops *ops, const struct cli_catalog_request *req)
{
	struct ctx c;
	memset(&c, 0, sizeof(c));
	c.ops = ops;
	c.req = req;
	c.calls = cJSON_CreateArray();
	const bool changes = req->verb == CLI_CATALOG_VERB_INSTALL || req->verb == CLI_CATALOG_VERB_UNINSTALL ||
	                     req->verb == CLI_CATALOG_VERB_UPDATE;
	if (changes) {
		c.items = cJSON_CreateArray();
	}
	// A catalog FILE is named absolutely from here on: the elevated engine does
	// not start in this process's directory. A URL is passed as written.
	if (req->catalog != NULL && !is_url(req->catalog) && ops->absolute_path != NULL &&
	    !ops->absolute_path(ops->ud, req->catalog, c.catalog, sizeof(c.catalog))) {
		c.catalog[0] = '\0';
	}

	for (int i = 0; i < req->n_accept && i < CLI_CATALOG_MAX_ACCEPT; i++) {
		(void)snprintf(c.accept[i], sizeof(c.accept[i]), "%s", req->accept[i]);
		c.accept_ptr[i] = c.accept[i];
		c.n_accept++;
	}
	if (ops->user_name == NULL || !ops->user_name(ops->ud, c.user, sizeof(c.user))) {
		c.user[0] = '\0';
	}

	if (ops->engine == NULL) {
		// No engine, no answer: never a stub listing.
		char msg[600];
		(void)snprintf(msg, sizeof(msg), "displayxr-cli catalog: %s",
		               ops->engine_missing != NULL ? ops->engine_missing
		                                           : cli_catalog_exit_message(CLI_CATALOG_EXIT_NO_ENGINE));
		c.exit_code = CLI_CATALOG_EXIT_NO_ENGINE;
		return finish(&c, msg, NULL);
	}

	if (req->allow_runtime) {
		// Reserved. See NOT_FROM_HERE: the engine cannot replace the runtime it runs from.
		c.exit_code = CLI_CATALOG_EXIT_NOT_FROM_HERE;
		return finish(&c, "--allow-runtime is not available yet: " NOT_FROM_HERE, NULL);
	}

	switch (req->verb) {
	case CLI_CATALOG_VERB_LIST:
	case CLI_CATALOG_VERB_OUTDATED: return do_list(&c);
	case CLI_CATALOG_VERB_SHOW: return do_show(&c);
	case CLI_CATALOG_VERB_INSTALL: return do_install(&c);
	case CLI_CATALOG_VERB_UNINSTALL: return do_uninstall(&c);
	case CLI_CATALOG_VERB_UPDATE: return do_update(&c);
	default: break;
	}
	c.exit_code = CLI_CATALOG_EXIT_USAGE;
	return finish(&c, NULL, NULL);
}

int
cli_catalog_main(const struct cli_catalog_ops *ops, int argc, const char **argv)
{
	struct cli_catalog_request req;
	char err[240];
	if (argc >= 3 && (strcmp(argv[2], "help") == 0 || strcmp(argv[2], "--help") == 0)) {
		cli_catalog_print_usage(ops->out);
		return CLI_CATALOG_EXIT_OK;
	}
	if (!cli_catalog_parse(argc, argv, &req, err, sizeof(err))) {
		fprintf(ops->err, "error: %s.\n\n", err);
		cli_catalog_print_usage(ops->err);
		return CLI_CATALOG_EXIT_USAGE;
	}
	return cli_catalog_execute(ops, &req);
}
