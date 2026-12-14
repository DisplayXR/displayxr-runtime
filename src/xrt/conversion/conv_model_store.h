// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The runtime-owned conversion model store (ADR-053 decision 7, P4).
 *
 * One machine-wide, content-addressed store of model blobs that every
 * conversion provider resolves its models from (host ops `model_resolve` /
 * `model_request`, xrt_conversion_plugin.h). Layout, write protocol and read
 * check are the browser's model-distribution contract, unchanged, so a store
 * the browser installer provisioned is adopted as is:
 *
 *     <root>/
 *       displayxr-runtime.owner       the runtime owns this root (the browser
 *                                     uninstaller must not delete blobs/)
 *       packs/<pack>.models.json      a pack this store provisioned (schema 2)
 *       blobs/<sha256>                model bytes; immutable, lowercase hex
 *       blobs/<sha256>.ok             stamp, written LAST, "<sha256> <size>\n"
 *       blobs/<sha256>.<nonce>.part   an in-flight / interrupted download
 *
 * Root, in this order (conversion-provider-discovery.md §5.1):
 *   Windows: HKLM\Software\DisplayXR\Models\Path, then the browser's
 *            HKLM\Software\DisplayXR\Browser\ModelsPath, then
 *            %ProgramData%\DisplayXR\Models.
 *   POSIX:   $XDG_DATA_HOME/displayxr/models (default ~/.local/share) when
 *            writable, else the packaged root /var/lib/displayxr/models.
 *   `DXR_CONV_MODELS_ROOT` (environment of the process that owns the store)
 *   overrides all of them: tests and dev boxes only.
 *
 * Downloader: `file://` everywhere; `http(s)://` with WinHTTP on Windows and
 * libcurl, loaded at run time (no link-time dependency), on macOS and desktop
 * Linux (#2195). Both feed the same write protocol below.
 *
 * Write protocol (host, CLI `conv models fetch`, installer pre-fetch):
 * download to `<sha>.<nonce>.part`, check the size, then the sha256 (mismatch:
 * delete the part), rename without replace (target exists: another writer won,
 * delete ours and read-check theirs), stamp last.
 *
 * Verify rule (ADR-057 amendment 2026-11-22): a blob is hashed ONCE, when it
 * enters the store (a download hashes while it streams; a blob a local build
 * wrote without a stamp is hashed by the first request, then stamped). On
 * every load, in any process, the check is stamp + size + a trusted writer
 * (this user, or an administrator / root): no hash. A wrong size reads ABSENT
 * and the next request rejects it. A blob another local user wrote, and every
 * stamped blob under DXR_CONV_STORE_FULL_VERIFY=1 (or cfg.full_verify), is
 * hashed on its first load per process, as before; `conv models verify`
 * always hashes. A mismatch is a tampered blob: it is deleted (when the ACL
 * lets us) and fetched again, or FAILED(MODEL).
 *
 * Threads: one worker per store does every blocking step (hash, download).
 * conv_model_store_resolve() never blocks on I/O beyond a stat of the blob,
 * its owner and its stamp, so it is safe from a provider's [C] slot.
 *
 * @ingroup aux_conversion
 */

#pragma once

#include "xrt/xrt_config_os.h"
#include "xrt/xrt_conversion_plugin.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CONV_STORE_PATH_MAX 512
#define CONV_STORE_SHA_HEX 65     //!< 64 hex + NUL
#define CONV_STORE_MAX_PACKS 8
#define CONV_STORE_MAX_MODELS 32  //!< per pack
#define CONV_STORE_MAX_VARIANTS 6 //!< per model
#define CONV_STORE_MAX_FILES 4    //!< per variant
#define CONV_STORE_MAX_DEFAULTS 8 //!< `defaults` entries per pack
#define CONV_STORE_MAX_BLOBS 128  //!< distinct blobs tracked by one store

//! Owner marker the runtime (installer or store) writes at the root.
#define CONV_STORE_OWNER_MARKER "displayxr-runtime.owner"

/*
 *
 * Root resolution.
 *
 */

/*! Every input of the root order, injectable for tests (NULL or "" = unset). */
struct conv_store_root_inputs
{
	const char *env_override;        //!< DXR_CONV_MODELS_ROOT
	const char *models_path;         //!< HKLM\Software\DisplayXR\Models\Path
	const char *browser_models_path; //!< HKLM\Software\DisplayXR\Browser\ModelsPath
	const char *program_data;        //!< %ProgramData% (Windows)
	const char *xdg_data_home;       //!< $XDG_DATA_HOME, else $HOME/.local/share (POSIX)
	bool xdg_writable;               //!< the XDG root (or its nearest existing parent) is writable
	bool windows;                    //!< which order applies
};

/*!
 * The root from @p in, in the documented order. Writes a short name of the
 * winning source into @p source ("env", "HKLM Models\\Path", ...). False only
 * when nothing usable is set (Windows without %ProgramData%).
 */
bool
conv_store_root_from(const struct conv_store_root_inputs *in,
                     char *out,
                     size_t out_size,
                     char *source,
                     size_t source_size);

/*! The root for this process: real registry (64-bit view) / environment. */
bool
conv_store_root_resolve(char *out, size_t out_size, char *source, size_t source_size);


/*
 *
 * Pack manifests (schema 2, discovery spec §5.2).
 *
 */

struct conv_pack_file
{
	char role[16];   //!< "model" (default), "data", ...
	char format[16]; //!< "onnx", ...: the blob URL extension
	char sha256[CONV_STORE_SHA_HEX];
	uint64_t size;
};

struct conv_pack_variant
{
	char id[48];
	char backend[48];
	char ep[64]; //!< the execution providers it runs on, "dml,openvino,cpu" ("" = not stated)
	uint32_t file_count;
	struct conv_pack_file files[CONV_STORE_MAX_FILES];
};

/*! @name conv_pack_auth::kind (ADR-057 §5) @{ */
#define CONV_PACK_AUTH_NONE 0u
#define CONV_PACK_AUTH_BEARER 1u      //!< `Authorization: Bearer <token>` (an auth server, a private release)
#define CONV_PACK_AUTH_HUGGINGFACE 2u //!< a gated Hugging Face repository (its token, sent as a bearer)
/*! @} */

/*!
 * A model's optional `auth` block (ADR-057 §5): how its bytes are fetched
 * when the source is gated. Names a credential; the secret is read from the
 * OS credential store (u_credential.h) by the downloader, at fetch time, and
 * never stored anywhere else. Sent only over https, and only to the host the
 * URL names (never forwarded across a redirect to another host).
 */
struct conv_pack_auth
{
	uint32_t kind;        //!< CONV_PACK_AUTH_*
	char credential[128]; //!< credential-store name ("" when kind is NONE)
};

/*
 * Locally built models (discovery spec §5.6, ADR-057 amendment 2026-11-27):
 * a model whose `local_build` names a `tool` and `sources` can be built by the
 * runtime itself, on the user's explicit request (`conv models fetch`), by a
 * signed builder. The pack keeps these blocks in conv_pack::builds[] (a pack
 * has at most a few buildable models), indexed from the model.
 */
#define CONV_STORE_MAX_BUILDS 8   //!< buildable models per pack
#define CONV_STORE_MAX_SOURCES 2  //!< `local_build.sources[]` per model
#define CONV_STORE_MAX_BUILD_OS 4 //!< `local_build.needs.os[]` entries

//! A source's licence (§5.6.1): what `--accept-license` names and the text the user reads.
struct conv_pack_source_license
{
	char id[48];                          //!< what --accept-license must equal; [A-Za-z0-9._-]
	char name[128];                       //!< shown to the user
	char link[256];                       //!< the upstream licence at the pinned revision
	char text[128];                       //!< file name beside the pack manifest (no directory part)
	char text_sha256[CONV_STORE_SHA_HEX]; //!< of that file; what an acceptance record names
};

//! One `local_build.sources[]` entry: an upstream file the store downloads for the builder.
struct conv_pack_source
{
	char role[32]; //!< the builder's --source <role>=...
	char url[CONV_STORE_PATH_MAX];
	char revision[64]; //!< informational (the url names it)
	char sha256[CONV_STORE_SHA_HEX];
	uint64_t size;
	struct conv_pack_auth auth; //!< §5.5 rules; kind NONE = public
	struct conv_pack_source_license license;
};

//! A model's runtime-buildable `local_build` block (§5.6.1).
struct conv_pack_build
{
	uint32_t model; //!< index into conv_pack::models
	char script_version[32];
	char recipe[48];  //!< build recipe id; models that share it are built in one run
	char variant[48]; //!< the builder's --variant that produces this model's files
	char tool_id[64]; //!< registered id: ModelBuilders\<id> / <id>.json
	char tool_catalog_id[64];
	char tool_min_version[32];
	char tool_signer[32]; //!< "first-party" (the only value today)
	uint32_t source_count;
	struct conv_pack_source sources[CONV_STORE_MAX_SOURCES];
	uint64_t needs_ram_mb;                //!< the build's peak physical memory
	uint64_t needs_disk_mb;               //!< sources + work files + output, on the store's volume
	uint32_t os_count;                    //!< 0 = any OS
	char os[CONV_STORE_MAX_BUILD_OS][32]; //!< "windows>=10.0.19041", "linux", "macos"
};

struct conv_pack_model
{
	char name[64];
	char version[32];
	char task[32];
	char spdx[48];
	bool commercial; //!< AND over the model and every dependency (missing = false)
	bool prefetch;   //!< in the installer's default pre-fetch set
	/*! ADR-057 §5: an optional per-model download URL (Apple's CDN, a Hugging
	 *  Face `resolve` URL) that overrides `<blobBaseUrl>/<sha256>.<format>` for
	 *  the model's `model`-role file. The file's sha256 + size still identify
	 *  the bytes; every variant's `model` file must therefore be the same blob
	 *  (url_sha256), or the pack is refused as ambiguous. "" = none. */
	char url[CONV_STORE_PATH_MAX];
	char url_sha256[CONV_STORE_SHA_HEX]; //!< the blob `url` serves ("" when url is "")
	struct conv_pack_auth auth;          //!< ADR-057 §5; kind NONE = public
	/*! ADR-057 §5: the model's `local_build.script` — its bytes are built on
	 *  this box by that (deterministic) script, never published. A missing
	 *  blob is then `build-locally`, not a network failure; a `url` /
	 *  `blobBaseUrl` still serves as a mirror when one answers. "" = none. */
	char local_build[128];
	/*! §5.6: the runtime can build it (its `local_build` carries recipe, variant,
	 *  tool and sources); conv_pack::builds[build] holds the block. */
	bool buildable;
	uint32_t build; //!< index into conv_pack::builds (valid when buildable)
	uint32_t variant_count;
	struct conv_pack_variant variants[CONV_STORE_MAX_VARIANTS];
};

struct conv_pack_default
{
	char task[32];
	char low[64], medium[64], high[64];
};

struct conv_pack
{
	char pack[64];
	char provider[64];
	char generated[32];
	char blob_base_url[CONV_STORE_PATH_MAX]; //!< as written
	char base_dir[CONV_STORE_PATH_MAX];      //!< the manifest's directory (relative base URLs)
	char manifest_path[CONV_STORE_PATH_MAX]; //!< "" when parsed from memory
	uint32_t model_count;
	struct conv_pack_model models[CONV_STORE_MAX_MODELS];
	uint32_t default_count;
	struct conv_pack_default defaults[CONV_STORE_MAX_DEFAULTS];
	uint32_t build_count;
	struct conv_pack_build builds[CONV_STORE_MAX_BUILDS]; //!< §5.6 buildable models' blocks
};

/*!
 * Parse one schema-2 manifest from @p json. @p base_dir resolves a relative
 * `blobBaseUrl`. False with @p err filled on any schema violation: schema != 2,
 * missing pack / models, a file without a 64-hex sha256 or a size, a
 * `defaults` entry naming a model the pack does not have.
 */
bool
conv_pack_parse(const char *json, const char *base_dir, struct conv_pack *out, char *err, size_t err_size);

//! conv_pack_parse() of a file (base_dir = its directory).
bool
conv_pack_load(const char *path, struct conv_pack *out, char *err, size_t err_size);

/*!
 * The download URL of @p f: `<blobBaseUrl>/<sha256>.<format>` (no extension
 * when the format is empty). A relative base URL (no scheme) is resolved
 * against the manifest's directory and returned as a `file://` URL.
 */
void
conv_pack_blob_url(const struct conv_pack *p, const struct conv_pack_file *f, char *out, size_t out_size);

/*!
 * The download URL of file @p f of model @p m: the model's own `url` when it
 * serves that blob (ADR-057 §5), else conv_pack_blob_url().
 */
void
conv_pack_file_url(const struct conv_pack *p,
                   const struct conv_pack_model *m,
                   const struct conv_pack_file *f,
                   char *out,
                   size_t out_size);

//! "bearer" / "huggingface" -> CONV_PACK_AUTH_*; false for anything else.
bool
conv_pack_auth_kind_parse(const char *s, uint32_t *out);

/*!
 * conv_pack_load() of a local path, a `file://` URL, or an `http(s)://` URL
 * fetched into memory (WinHTTP on Windows, libcurl loaded at run time on
 * POSIX); a remote manifest's relative `blobBaseUrl` resolves against the
 * manifest URL's directory.
 */
bool
conv_pack_load_url(const char *url_or_path, struct conv_pack *out, char *err, size_t err_size);

//! Model @p name of @p p (NULL = none).
const struct conv_pack_model *
conv_pack_find_model(const struct conv_pack *p, const char *name);

//! The §5.6 build block of @p m (NULL when it is not runtime-buildable).
const struct conv_pack_build *
conv_pack_model_build(const struct conv_pack *p, const struct conv_pack_model *m);

/*!
 * The path of a source licence's text file: `license.text` beside the pack
 * manifest (§5.6.1). False when the pack was not loaded from a local file.
 */
bool
conv_pack_license_text_path(const struct conv_pack *p,
                            const struct conv_pack_source_license *l,
                            char *out,
                            size_t out_size);

/*!
 * Hash the licence text file and compare it with `text_sha256`. False (with
 * @p err) when it is missing, unreadable or another text: no row may then
 * offer the build (§5.6.1).
 */
bool
conv_pack_license_text_verify(const struct conv_pack *p,
                              const struct conv_pack_source_license *l,
                              char *err,
                              size_t err_size);


/*
 *
 * The store.
 *
 */

struct conv_model_store;

/*! Download progress of one blob, from the worker / calling thread. */
typedef void (*conv_store_progress_fn)(void *user, const char *sha256, uint64_t done, uint64_t total);

/*!
 * §5.6.3 / §5.6.4: has this process's user accepted licence @p licence_id
 * with text hash @p text_sha256? The store asks before it hands out a model
 * whose `local_build.sources` carry a licence; NULL = never accepted.
 */
typedef bool (*conv_store_licence_fn)(void *user, const char *licence_id, const char *text_sha256);

//! What the §5.4 policy says right now (see @ref conv_store_policy_fn).
struct conv_store_policy
{
	bool allow_downloads;
	bool allow_research_only;
};

/*!
 * Read the policy now. A store with a policy source asks it when a decision
 * depends on the policy: on every request, and on a resolve of a non-commercial
 * model or of one a policy refused before. A resolve of a commercial model that
 * was not refused never asks. Called with the store's lock held: it must not
 * call back into the store. False = unreadable, the last policy stays.
 */
typedef bool (*conv_store_policy_fn)(void *user, struct conv_store_policy *out);

struct conv_model_store_config
{
	char root[CONV_STORE_PATH_MAX];     //!< "" = conv_store_root_resolve()
	bool allow_downloads;               //!< false: a missing blob is ABSENT(policy)
	bool allow_research_only;           //!< AllowResearchOnly: non-commercial models may be fetched / loaded
	char nonce[48];                     //!< .part nonce; "" = "<pid>-<random>"; the installer uses "installer"
	conv_store_progress_fn on_progress; //!< optional; rate-limited (2 Hz / 5 %, plus the last chunk)
	void *user;
	uint32_t chunk_bytes; //!< copy / read chunk (0 = 1 MiB)
	uint32_t throttle_ms; //!< sleep per chunk (tests: an observable DOWNLOADING)
	/*! Hash every stamped blob again on its first load per process. Off by default:
	 *  a blob is hashed once, when it enters the store, and size-checked on every
	 *  load (ADR-057 amendment 2026-11-22). DXR_CONV_STORE_FULL_VERIFY=1 in the
	 *  hosting process turns it on too. */
	bool full_verify;
	//! §5.6.3 hand-out rule; NULL = a model with sourced licences is never handed out.
	conv_store_licence_fn licence_accepted;
	void *licence_user;
	//! Live policy; NULL = only conv_model_store_set_policy() changes it.
	conv_store_policy_fn policy_read;
	void *policy_user;
};

//! Defaults: allow_downloads = true, everything else zero.
void
conv_model_store_config_defaults(struct conv_model_store_config *cfg);

//! Create (starts the worker). The root is NOT created until a blob is written.
bool
conv_model_store_create(const struct conv_model_store_config *cfg, struct conv_model_store **out);

void
conv_model_store_destroy(struct conv_model_store **s);

const char *
conv_model_store_root(const struct conv_model_store *s);

//! Replace the policy (allow_downloads / allow_research_only); clears ABSENT(policy) marks.
void
conv_model_store_set_policy(struct conv_model_store *s, bool allow_downloads, bool allow_research_only);

//! Follow a live policy instead of waiting for conv_model_store_set_policy(); NULL stops.
void
conv_model_store_set_policy_source(struct conv_model_store *s, conv_store_policy_fn fn, void *user);

//! Replace the licence checker (§5.6.3); clears ABSENT(policy) marks.
void
conv_model_store_set_licence_check(struct conv_model_store *s, conv_store_licence_fn fn, void *user);

//! Register a pack (copied). Same pack id again replaces it.
bool
conv_model_store_add_pack(struct conv_model_store *s, const struct conv_pack *p);

//! conv_pack_load() + add. Logs (WARN) and returns false on a bad manifest.
bool
conv_model_store_add_pack_file(struct conv_model_store *s, const char *path);

uint32_t
conv_model_store_pack_count(struct conv_model_store *s);

//! A copy of pack @p i (false past the end).
bool
conv_model_store_get_pack(struct conv_model_store *s, uint32_t i, struct conv_pack *out);

/*!
 * Host op `model_resolve`. @p ref = "<pack>/<model>[/<variant>]" or a 64-hex
 * sha256. Never blocks on hashing or the network. out->state:
 *  - READY: every file present at its size and stamped (verified when it
 *    entered the store); out->path = the variant's "model" file (else its
 *    first file);
 *  - INSTALLED: on disk and stamped but this process must hash it first
 *    (full verify, or another user wrote it): call model_request to verify it;
 *  - WARMING: the worker is verifying it now;
 *  - DOWNLOADING: in flight, progress = bytes / total over the files;
 *  - ABSENT: not in the store (failure_reason XRT_CONV_FAIL_POLICY when a
 *    request was refused by policy: downloads off, or a research-only model
 *    without AllowResearchOnly);
 *  - FAILED: download / verify failed (NETWORK = retryable, MODEL = bad bytes).
 * Returns false only for an unknown ref (state ABSENT, reason MODEL).
 */
bool
conv_model_store_resolve(struct conv_model_store *s, const char *ref, struct xrt_conv_model_location *out);

/*!
 * Host op `model_request`: queue verification / download of every file of
 * @p ref that is not READY. Concurrent requests for one sha256 share one job.
 * False when the ref is unknown or policy refuses it (resolve then reports
 * ABSENT(policy)). A FAILED blob is retried by a new request.
 */
bool
conv_model_store_request(struct conv_model_store *s, const char *ref);

/*! Block until nothing is queued or in flight, or @p timeout_ms passed. True = idle. */
bool
conv_model_store_wait_idle(struct conv_model_store *s, uint32_t timeout_ms);


/*
 *
 * Synchronous operations (CLI, installer pre-fetch). Each runs the same write
 * protocol on the calling thread.
 *
 */

/*! Result of one blob operation. */
enum conv_store_blob_result
{
	CONV_STORE_BLOB_OK = 0,          //!< present, verified (or freshly written)
	CONV_STORE_BLOB_SKIPPED,         //!< stamped at the right size: left alone (installer never re-hashes)
	CONV_STORE_BLOB_MISSING,         //!< not present (verify)
	CONV_STORE_BLOB_TAMPERED,        //!< present + stamped, wrong bytes: deleted
	CONV_STORE_BLOB_TAMPERED_LOCKED, //!< wrong bytes we may not delete (ACL)
	CONV_STORE_BLOB_BAD_DOWNLOAD,    //!< downloaded bytes failed size / hash: part deleted
	CONV_STORE_BLOB_NETWORK,         //!< fetch failed (unreachable, HTTP error, no downloader)
	CONV_STORE_BLOB_POLICY,          //!< refused: downloads off or research-only
	CONV_STORE_BLOB_IO,              //!< cannot create / write / rename in the store
	CONV_STORE_BLOB_CANCELLED,       //!< the store is shutting down
	CONV_STORE_BLOB_AUTH,            //!< the model's credential is missing / unreadable, or was refused (ADR-057)
	CONV_STORE_BLOB_LOCAL_BUILD,     //!< not in the store and no source answered: build it locally (`local_build`)
};

const char *
conv_store_blob_result_str(enum conv_store_blob_result r);

/*!
 * Can this process download `http(s)://` blobs? Windows: always (WinHTTP).
 * POSIX: libcurl could be loaded; false with @p why filled otherwise (a Linux
 * box without libcurl.so.4), and such a download ends CONV_STORE_BLOB_NETWORK.
 */
bool
conv_model_store_http_available(char *why, size_t why_size);

/*!
 * Fetch every file of @p m (variant @p variant, NULL = every variant) with
 * the write protocol. @p skip_stamped: a stamped blob of the right size is
 * skipped without hashing (the installer's upgrade rule: never re-hash, never
 * replace a blob a running process may have mapped). Honours the policy
 * (research-only models refused without AllowResearchOnly). On success the
 * pack is recorded under packs/.
 */
enum conv_store_blob_result
conv_model_store_fetch_model(struct conv_model_store *s,
                             const struct conv_pack *p,
                             const struct conv_pack_model *m,
                             const char *variant,
                             bool skip_stamped);

/*! Re-hash one blob in the store (always, whatever full_verify says); deletes it
 *  (and its stamp) when tampered. `conv models verify`. */
enum conv_store_blob_result
conv_model_store_verify_blob(struct conv_model_store *s, const char *sha256, uint64_t size);

/*! How many full hashes of a store file this store ran (tests; diagnostics). */
uint64_t
conv_model_store_hash_count(struct conv_model_store *s);

/*! One blob's on-disk state (no hashing). */
struct conv_store_blob_disk
{
	bool present;        //!< blobs/<sha> exists
	bool stamped;        //!< blobs/<sha>.ok exists
	uint64_t size;       //!< size of blobs/<sha>
	uint64_t part_bytes; //!< largest .part for it (0 = none)
};

void
conv_model_store_blob_disk(struct conv_model_store *s, const char *sha256, struct conv_store_blob_disk *out);

/*!
 * Delete every blob (+ stamp, + .part) that no registered pack references.
 * Returns how many blobs were deleted; @p bytes_out their bytes. Never
 * automatic (spec §5.1): the CLI's `conv models prune` only.
 */
uint32_t
conv_model_store_prune(struct conv_model_store *s, uint64_t *bytes_out);

/*!
 * Create the root (and blobs/, packs/) when missing. A root this call creates
 * gets the owner marker and, on Windows, the store ACL: SYSTEM and
 * Administrators full, BUILTIN\Users read everywhere + create-files /
 * create-folders on directories (the service and the browser run as the
 * logged-in user), ALL APPLICATION PACKAGES read (AppContainer readers),
 * CREATOR OWNER full on what a writer creates. An existing root's ACL is
 * left alone.
 */
bool
conv_model_store_ensure_root(struct conv_model_store *s);

#ifdef XRT_OS_WINDOWS
//! The SDDL conv_model_store_ensure_root() applies to a root it creates.
#define CONV_STORE_ROOT_SDDL                                                                                           \
	"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)(A;CI;0x6;;;BU)(A;OICIIO;FA;;;CO)"                \
	"(A;OICI;0x1200a9;;;AC)"
#endif


/*
 *
 * Per-pack summary (status snapshot rows, `conv models list`).
 *
 */

struct conv_store_pack_summary
{
	char pack[64];
	char provider[64];
	char state[16]; //!< "installed" | "downloading" | "partial" | "evicted" | "absent"
	uint32_t models;
	uint32_t models_installed;
	uint32_t research_models; //!< models whose licence is not commercial
	uint64_t bytes_total;     //!< distinct blobs of every model
	uint64_t bytes_installed;
	uint64_t download_done; //!< in-flight bytes (this process, else .part sizes)
	uint64_t download_total;
};

/*!
 * Summarise pack @p i from disk + this store's in-flight jobs. "installed":
 * every blob of the pack's default set (its `prefetch` models; every model
 * when none is flagged) is stamped at the right size; "downloading": a blob of
 * the pack is in flight (or has a .part); "evicted": the store provisioned the
 * pack (packs/<pack>.models.json) but default-set blobs are gone, e.g. wiped by
 * an older browser uninstaller (never a latched failure: a request re-fetches);
 * "partial": some blobs present; "absent": none.
 */
bool
conv_model_store_pack_summary(struct conv_model_store *s, uint32_t i, struct conv_store_pack_summary *out);


/*
 *
 * Host glue: one process-wide store behind the two host ops, shared by the
 * in-service host (service_conversion.c) and the satellite host
 * (conv_host_provider.c). The ops carry no provider context (spec §2.1), so
 * the store serves the union of the packs it was given.
 *
 */

/*!
 * A registered pack path (`Packs` / `packs[]`) as a file path: absolute paths
 * as they are, relative ones under the directory of @p binary_path.
 */
void
conv_store_pack_path(const char *pack, const char *binary_path, char *out, size_t out_size);

/*!
 * (Re)configure the process store: packs are added (manifest paths), the
 * policy replaced. Creates the store on first call. Thread-safe.
 */
void
conv_store_host_configure(const char *const *pack_paths,
                          uint32_t pack_count,
                          bool allow_downloads,
                          bool allow_research_only);

/*!
 * The licence checker of the process store (§5.6.3 hand-out); kept across
 * conv_store_host_configure() calls. The hosts set it to the per-user
 * acceptance record reader (target_conv_licence_accepted).
 */
void
conv_store_host_set_licence_check(conv_store_licence_fn fn, void *user);

/*!
 * The live policy of the process store; kept across conv_store_host_configure()
 * calls. For a process nothing tells about a policy change: the satellite host.
 * The service is told by its component watch; a CLI run keeps the policy it
 * resolved at start (with its own flags).
 */
void
conv_store_host_set_policy_source(conv_store_policy_fn fn, void *user);

//! The process store (NULL before conv_store_host_configure()).
struct conv_model_store *
conv_store_host_get(void);

//! `xrt_conversion_plugin_host_iface::model_resolve` over the process store.
bool
conv_store_host_model_resolve(const char *ref, struct xrt_conv_model_location *out);

//! `xrt_conversion_plugin_host_iface::model_request` over the process store.
bool
conv_store_host_model_request(const char *ref);

//! Tear down the process store (tests; process exit).
void
conv_store_host_shutdown(void);

#ifdef __cplusplus
}
#endif
