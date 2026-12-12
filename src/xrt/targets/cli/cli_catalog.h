// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli catalog`: a thin front end over the install engine
 *         `dxr-get` (ADR-064 step 4).
 *
 * Nothing here reads a catalog, checks a signature or downloads a file: every
 * answer is `dxr-get`'s (docs/specs/runtime/dxr-get.md). This module maps the
 * `catalog` verbs to engine command lines, relays the engine's exit code with
 * a one-line message, wraps the engine's JSON without renaming its fields,
 * and, for the verbs that change the machine, starts the engine elevated when
 * the engine says elevation is all that is missing.
 *
 * Two halves, like `dxr-get` itself:
 *  - cli_catalog.c: every decision. No operating-system calls; the engine is
 *    reached through @ref cli_catalog_ops, so the unit test drives it with a
 *    fake engine on every platform (tests/tests_cli_catalog.cpp).
 *  - cli_catalog_os.c: finding the engine, running it with a bounded wait,
 *    the elevated start (Windows: the `ShellExecuteEx` "runas" relaunch;
 *    Linux: pkexec).
 *
 * The engine path is a field of the ops table the caller fills. The CLI fills
 * it from @ref cli_catalog_os_locate_engine only; there is no environment
 * variable or argument that names another engine, because the path may be
 * started elevated.
 *
 * @ingroup targets_cli
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct cJSON;

/*
 *
 * Exit codes.
 *
 */

/*!
 * The engine's exit codes (dxr-get.md § Exit codes) are returned unchanged.
 * These are the front end's own, chosen outside the engine's range.
 */
enum cli_catalog_exit
{
	CLI_CATALOG_EXIT_OK = 0,
	CLI_CATALOG_EXIT_USAGE = 2,          //!< same value as the engine's usage code
	CLI_CATALOG_EXIT_OFFLINE = 10,       //!< engine
	CLI_CATALOG_EXIT_NOT_FETCHABLE = 40, //!< engine; also `show` / `update` of an id the catalog does not list
	CLI_CATALOG_EXIT_INCOMPATIBLE = 41,  //!< engine
	CLI_CATALOG_EXIT_NOT_INSTALLED = 42, //!< engine; also `update` of an item that is not installed
	//! engine: a prerequisite's licence is not accepted (`--accept-license`, or the prompt was declined)
	CLI_CATALOG_EXIT_NEEDS_ACCEPTANCE = 44,
	//! engine: installed, but the licence acceptance could not be recorded
	CLI_CATALOG_EXIT_TERMS_NOT_RECORDED = 45,
	CLI_CATALOG_EXIT_NEEDS_ELEVATION = 50, //!< engine; also "the elevation prompt was declined"
	CLI_CATALOG_EXIT_NO_ENGINE = 60,       //!< dxr-get is not installed, or this platform (macOS) has no engine yet
	//! dxr-get could not be started; also: several items were not started elevated, for want of a log channel
	CLI_CATALOG_EXIT_SPAWN = 61,
	CLI_CATALOG_EXIT_TIMEOUT = 62, //!< dxr-get was still running when the bounded wait ended
	//! dxr-get's output was not the JSON document the verb promises, or it reported no result for an item
	CLI_CATALOG_EXIT_BAD_OUTPUT = 63,
	//! Refused here: replacing the runtime, whose directory the engine itself runs from.
	CLI_CATALOG_EXIT_NOT_FROM_HERE = 64,
	//! dxr-get is not a trusted engine (Windows: not validly signed; Linux: not a root-owned installed file), so it
	//! was not started elevated (`--allow-unsigned-engine`).
	CLI_CATALOG_EXIT_ENGINE_UNTRUSTED = 65,
};

//! One line for an exit code, the engine's or the front end's. Never NULL.
const char *
cli_catalog_exit_message(int code);

/*
 *
 * The engine, as the front end sees it.
 *
 */

enum cli_catalog_run_status
{
	CLI_CATALOG_RUN_OK = 0,         //!< the engine ran and exited; `exit_code` is valid
	CLI_CATALOG_RUN_FAILED,         //!< it could not be started
	CLI_CATALOG_RUN_TIMEOUT,        //!< it was still running when `timeout_ms` passed
	CLI_CATALOG_RUN_DECLINED,       //!< elevated start only: the user refused the prompt
	CLI_CATALOG_RUN_UNSUPPORTED,    //!< elevated start only: none is available here (Linux: no pkexec)
	CLI_CATALOG_RUN_NOT_AUTHORIZED, //!< elevated start only: not authorised, or authentication failed (pkexec 127)
};

//! One engine invocation.
struct cli_catalog_run
{
	const char *exe;         //!< the engine's path
	const char *const *args; //!< its arguments, without argv[0]
	int n_args;
	uint32_t timeout_ms;  //!< the bound on the whole wait
	bool capture_stdout;  //!< collect stdout into `out` instead of passing it through
	bool kill_on_timeout; //!< a read-only call may be ended; an install is left running

	char *out;     //!< captured stdout, NUL-terminated, `free()`d by the caller. NULL when not captured
	int exit_code; //!< valid when the status is CLI_CATALOG_RUN_OK
};

/*!
 * What the front end needs from its host. The CLI fills it with the functions
 * of cli_catalog_os.c; the unit test with its own.
 */
struct cli_catalog_ops
{
	void *ud;

	//! The engine's path, or NULL when there is none; then `engine_missing` says why.
	const char *engine;
	const char *engine_missing;

	//! Run the engine as this process's child, with this process's rights. stderr passes through.
	enum cli_catalog_run_status (*run)(void *ud, struct cli_catalog_run *r);

	//! Run the engine elevated (one consent prompt). Its output cannot be captured.
	enum cli_catalog_run_status (*run_elevated)(void *ud, struct cli_catalog_run *r);

	//! A person is at the terminal (stdin and stderr are terminals).
	bool (*is_interactive)(void *ud);

	/*!
	 * The Authenticode signer of @p path, or of this executable when @p path
	 * is NULL: true and its name in @p signer when the file carries a valid
	 * signature that chains to a trusted root. NULL: nothing can be verified,
	 * and the engine is then not started elevated without
	 * `--allow-unsigned-engine`.
	 */
	bool (*signer)(void *ud, const char *path, char *signer, size_t cap);

	/*!
	 * POSIX: may the engine at @p path be started elevated? The Linux
	 * counterpart of the signer test: the engine is a regular file owned by
	 * root that nobody else may write, in directories only root may write
	 * (the root-owned install locations `platform-trusted` vouches for). When
	 * set, it replaces the `signer` test; false with the reason in @p why.
	 */
	bool (*engine_owner_trusted)(void *ud, const char *path, char *why, size_t cap);

	/*!
	 * The elevated engine's stderr reaches the person directly (pkexec keeps
	 * the terminal), so its log channel is read for the `result:` lines only
	 * and not shown a second time.
	 */
	bool elevated_output_shown;

	/*!
	 * What to do instead when the elevated start was declined or not
	 * authorised (Linux: run the same command as root with sudo). Appended to
	 * those messages; NULL adds nothing (Windows).
	 */
	const char *elevation_hint;

	/*!
	 * Open the channel the elevated engine reports through (`--log-pipe`): a
	 * named pipe this process creates and reads, under a random token of 32
	 * hex digits that goes to @p token (at least 33 bytes). The engine is
	 * given the token, never a path, and writes to no file. May be NULL, or
	 * fail: a single item is then started without it (its exit code is the
	 * answer), several items are not started elevated at all.
	 */
	bool (*log_open)(void *ud, char *token, size_t cap);

	//! What the engine sent (the caller `free()`s the text; NULL when nothing), and close the channel.
	char *(*log_take)(void *ud, const char *token);

	/*!
	 * @p path as an absolute path, in @p out. For `--catalog <file>`: the
	 * elevated engine does not start in this process's directory. May be NULL.
	 */
	bool (*absolute_path)(void *ud, const char *path, char *out, size_t cap);

	/*!
	 * The licence state of the installed component @p registered_id of catalog
	 * class @p item_class, as its own class verb reports it (`<class> list
	 * --json` → `licence`). Returns the `licence` object (the caller owns it)
	 * and fills @p cell with the human cell; NULL when the class has no
	 * licence surface or the component is not registered. May be NULL.
	 */
	struct cJSON *(*licence)(void *ud, const char *item_class, const char *registered_id, char *cell, size_t cap);

	/*!
	 * Read one line the person at the terminal typed (without its line end).
	 * False on end of input. May be NULL: a prerequisite's licence is then
	 * never accepted here, only with `--accept-license`.
	 */
	bool (*read_line)(void *ud, char *line, size_t cap);

	/*!
	 * The user running this CLI (`DOMAIN\user`), handed to the engine as
	 * `--accepted-by`. Only a hint, recorded apart as `ClaimedBy`: who accepted
	 * is the interactive session's user, which the engine finds itself. May be NULL.
	 */
	bool (*user_name)(void *ud, char *name, size_t cap);

	/*!
	 * Write the UTF-8 text @p text (@p len bytes) to @p f so that every
	 * character shows as itself (Windows: a console gets it as UTF-16 through
	 * WriteConsoleW, whatever its code page). May be NULL: written as bytes.
	 */
	void (*write_text)(void *ud, FILE *f, const char *text, size_t len);

	FILE *out; //!< results (stdout)
	FILE *err; //!< messages (stderr)
};

/*
 *
 * The verbs.
 *
 */

enum cli_catalog_verb
{
	CLI_CATALOG_VERB_NONE = 0,
	CLI_CATALOG_VERB_LIST,
	CLI_CATALOG_VERB_SHOW,
	CLI_CATALOG_VERB_INSTALL,
	CLI_CATALOG_VERB_UNINSTALL,
	CLI_CATALOG_VERB_UPDATE,
	CLI_CATALOG_VERB_OUTDATED,
};

#define CLI_CATALOG_MAX_IDS 32
//! Most `--accept-license` arguments one command takes (the engine's own limit).
#define CLI_CATALOG_MAX_ACCEPT 8

//! A parsed `catalog …` command line.
struct cli_catalog_request
{
	enum cli_catalog_verb verb;
	const char *verb_name;
	bool json;
	bool elevate;        //!< `--elevate`: start the engine elevated even on a `--json` / non-interactive call
	bool no_elevate;     //!< `--no-elevate`: never start it elevated
	bool allow_runtime;  //!< `--allow-runtime`: reserved; refused with exit 64 until the engine can do it
	bool allow_unsigned_engine; //!< `--allow-unsigned-engine`: start an unsigned engine elevated (development)
	bool installed;      //!< `list --installed`
	bool use_default;    //!< `install --default`
	bool all;            //!< `update --all`
	const char *catalog; //!< `--catalog <url|file>`, handed to the engine as it is
	uint32_t timeout_s;  //!< `--timeout <seconds>`; 0 = the verb's default
	const char *ids[CLI_CATALOG_MAX_IDS];
	int n_ids;
	//! `--accept-license <name>=<sha256>` (install / update): handed to the engine as given.
	const char *accept[CLI_CATALOG_MAX_ACCEPT];
	int n_accept;
	//! The front end's word for who accepted (`--accepted-by`: a hint the engine records apart); never from the
	//! command line.
	const char *accepted_by;
};

/*!
 * Parse `argv[2..]` (argv[1] is `catalog`). False on a malformed call, with
 * the reason in @p err.
 */
bool
cli_catalog_parse(int argc, const char **argv, struct cli_catalog_request *out, char *err, size_t err_cap);

//! How long a verb waits for the engine, in milliseconds, honouring `--timeout`.
uint32_t
cli_catalog_timeout_ms(const struct cli_catalog_request *req, bool changes_machine);

/*!
 * The engine arguments of one `install` / `uninstall` call, in @p args
 * (at most @p cap, NULL-terminated when room): @p n_ids items, or none for
 * `install --default`. @p log_token: `--log-pipe <token>`. With acceptances
 * (`req->accept`), an `install` also gets `--accept-license` for each, and
 * `--front-end cli` (and `--accepted-by`) for the evidence. Returns the count.
 */
int
cli_catalog_engine_args(const struct cli_catalog_request *req,
                        const char *engine_verb,
                        const char *const *ids,
                        int n_ids,
                        bool no_runtime,
                        bool json,
                        const char *log_token,
                        const char **args,
                        int cap);

/*!
 * May the engine be started elevated? It must carry a valid Authenticode
 * signature whose signer is one of the first-party signers `dxr-get` itself
 * trusts (get_signers.h), and when this CLI is signed too, the CLI's signer.
 * False with the reason in @p why. `--allow-unsigned-engine` is the caller's
 * to honour, and the only way around it.
 */
bool
cli_catalog_engine_trusted(
    bool engine_signed, const char *engine_signer, bool self_signed, const char *self_signer, char *why, size_t cap);

/*!
 * One line of an engine log: `result: <id>: <exit code> <word>`, what
 * dxr-get writes at the end of each item of a several-item run. Returns 1
 * and fills @p id and @p code, or 0 for any other line.
 */
int
cli_catalog_parse_result_line(const char *line, char *id, size_t id_cap, int *code);

/*!
 * What the user should expect after an item of @p item_class was installed
 * or removed: which processes have re-read their components and which have
 * not. NULL when nothing in the runtime is affected (an application).
 */
const char *
cli_catalog_expectation(const char *item_class);

/*!
 * Quote one argument for a Windows command line, by the rules
 * `CommandLineToArgvW` and the C runtime read it back with. Pure string code,
 * so the host test covers it. Returns false when @p cap is too small.
 */
bool
cli_catalog_quote_arg(const char *arg, char *out, size_t cap);

void
cli_catalog_print_usage(FILE *f);

/*!
 * Run a parsed request. Returns the process exit code: the engine's, or one
 * of @ref cli_catalog_exit.
 */
int
cli_catalog_execute(const struct cli_catalog_ops *ops, const struct cli_catalog_request *req);

//! Parse and run: `displayxr-cli catalog …` with the given host.
int
cli_catalog_main(const struct cli_catalog_ops *ops, int argc, const char **argv);

/*
 *
 * The host (cli_catalog_os.c).
 *
 */

/*!
 * Find the installed engine: next to this executable, then in the runtime's
 * install directory (Windows: `HKLM\Software\DisplayXR\Runtime\InstallPath`;
 * Linux: `/usr/lib/displayxr/bin`). False with the reason in @p why when there
 * is none; always false on macOS, which has no engine yet.
 */
bool
cli_catalog_os_locate_engine(char *out, size_t cap, char *why, size_t why_cap);

enum cli_catalog_run_status
cli_catalog_os_run(void *ud, struct cli_catalog_run *r);

enum cli_catalog_run_status
cli_catalog_os_run_elevated(void *ud, struct cli_catalog_run *r);

bool
cli_catalog_os_is_interactive(void *ud);

bool
cli_catalog_os_signer(void *ud, const char *path, char *signer, size_t cap);

//! POSIX: the engine-ownership test of @ref cli_catalog_ops.engine_owner_trusted.
bool
cli_catalog_os_engine_owner_trusted(void *ud, const char *path, char *why, size_t cap);

bool
cli_catalog_os_log_open(void *ud, char *token, size_t cap);

char *
cli_catalog_os_log_take(void *ud, const char *token);

bool
cli_catalog_os_absolute_path(void *ud, const char *path, char *out, size_t cap);

bool
cli_catalog_os_read_line(void *ud, char *line, size_t cap);

void
cli_catalog_os_write_text(void *ud, FILE *f, const char *text, size_t len);

/*!
 * The licence text of a `dxr-get terms <name> --json` answer @p doc, as this
 * CLI shows it: only when the engine verified it, the answer names the hash
 * @p want_sha (the plan's), the bytes it carries (`bytes_base64`) hash to that
 * here, and they decode, with the strict rules of get_terms_text.h, in exactly
 * the encoding the answer declares. True with the UTF-8 text in @p text
 * (malloc'd; the caller frees). False otherwise, with @p why (empty when the
 * engine's exit code says it better): then nothing may be accepted.
 */
bool
cli_catalog_terms_text(const struct cJSON *doc, const char *want_sha, char **text, size_t *len, char *why, size_t cap);

bool
cli_catalog_os_user_name(void *ud, char *name, size_t cap);

/*!
 * This process's arguments as UTF-8 (Windows: read from the UTF-16 command
 * line, because the C runtime's `argv` is in the ANSI code page). NULL when
 * @p argc is not the count it finds, or on macOS and Linux: the caller then
 * uses its own `argv`. The array lives to the end of the process.
 */
const char **
cli_catalog_os_utf8_args(int argc);

#ifdef __cplusplus
}
#endif
