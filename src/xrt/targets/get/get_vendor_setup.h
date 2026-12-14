// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: a vendor's own installer, downloaded from the vendor and
 *         run visibly (`vendor-setup <id>`, docs/specs/runtime/dxr-get.md
 *         § A vendor's own installer).
 *
 * For an external prerequisite DisplayXR may neither host nor bundle. It is
 * the only path on which dxr-get starts a file signed by someone who is not a
 * publisher of the catalog, so what may run is decided HERE, in compiled
 * code: the table in get_vendor_setup.c binds one setup id to one catalog
 * item, one prerequisite, one Authenticode signer (full common name AND
 * organization) and one URL shape. The signed catalog supplies only the
 * version, size and SHA-256 within that; a catalog entry that says anything
 * else is refused. The installer gets no arguments and is never started
 * elevated by dxr-get: it asks Windows for permission itself.
 *
 * No OS calls: the machine comes in through @ref dxr_vendor_ops, which the
 * tests fake.
 */

#pragma once

#include "get.h"

#include "cjson/cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

//! What one setup id may be. Compiled in; never read from the catalog.
struct dxr_vendor_rule
{
	const char *id;          //!< `vendor_setup.id`, and the argument of `vendor-setup`
	const char *item_id;     //!< the catalog item that may name it
	const char *prereq_name; //!< the external prerequisite of that item
	const char *vendor;      //!< whose software it is, for a front end's words
	const char *signer_cn;   //!< Authenticode leaf subject CN, whole and case-sensitive
	const char *signer_org;  //!< Authenticode leaf subject O, whole and case-sensitive
	//! The URL is exactly `<url_dir><version>/<file_prefix><version><file_suffix>`.
	const char *url_dir;
	const char *file_prefix;
	const char *file_suffix;
	/*!
	 * A Windows service the software always registers. Where Windows says there
	 * is none, the prerequisite is missing whatever the catalog's `detect`
	 * found: an uninstaller can leave a file in use behind.
	 */
	const char *service;
};

//! A catalog's `vendor_setup`, checked against its rule.
struct dxr_vendor_setup
{
	const struct dxr_vendor_rule *rule;
	char version[32];
	char url[512];
	char file[128];
	char sha256[65]; //!< lowercase
	uint64_t size;
	char after[400]; //!< what the user does once it is installed (text only), "" when none
};

//! The rule about prerequisite @p prereq_name of item @p item_id, or NULL.
const struct dxr_vendor_rule *
dxr_vendor_rule_for(const char *item_id, const char *prereq_name);

//! The rule of @p id, or NULL: an id that is not compiled in names nothing dxr-get will run.
const struct dxr_vendor_rule *
dxr_vendor_rule_find(const char *id);

//! The rules in order; NULL past the last.
const struct dxr_vendor_rule *
dxr_vendor_rule_at(int i);

/*!
 * Read and check the `vendor_setup` of the external requirement @p req of
 * catalog item @p item_id, for platform @p platform. false with @p why when
 * there is none (@p why ""), or when anything in it is outside the rule.
 */
bool
dxr_vendor_setup_read(const char *item_id,
                      const cJSON *req,
                      const char *platform,
                      struct dxr_vendor_setup *out,
                      char *why,
                      size_t why_size);

//! Both names are the rule's, whole. A part of a name, or another case, is another signer.
bool
dxr_vendor_signer_ok(const struct dxr_vendor_rule *rule, const char *cn, const char *org);

//! How starting the installer ended.
enum dxr_vendor_run
{
	DXR_VENDOR_RUN_ENDED,         //!< it ran and ended; the exit code is only logged and weighed, never trusted
	DXR_VENDOR_RUN_DECLINED,      //!< Windows' permission prompt was answered No before it started
	DXR_VENDOR_RUN_FAILED,        //!< it could not be started
	DXR_VENDOR_RUN_STILL_RUNNING, //!< it is still open after the longest wait
};

//! The machine, for @ref dxr_vendor_setup_run. Every member is required.
struct dxr_vendor_ops
{
	void *user;
	//! This process is elevated: the installer would inherit that.
	bool (*is_elevated)(void *user);
	//! Is the prerequisite on this machine (the catalog's `detect` rules)?
	bool (*present)(void *user);
	//! Take the one-at-a-time lock of this setup. false: another run holds it.
	bool (*begin)(void *user, const struct dxr_vendor_setup *s);
	//! Download to the resumable partial file. No redirect is followed. DXR_GET_OK or DXR_GET_DOWNLOAD.
	int (*download)(void *user, const struct dxr_vendor_setup *s);
	//! Move the file into a new directory and open it so that nobody can change it until @p end.
	bool (*hold)(void *user, const struct dxr_vendor_setup *s);
	//! Size and SHA-256 of the held file, read through the handle that holds it.
	bool (*measure)(void *user, uint64_t *size, char sha256[65]);
	//! Authenticode of the held file, through that handle: valid, and by whom.
	bool (*signer)(void *user, char *cn, size_t cn_size, char *org, size_t org_size);
	//! Start the held file with its window shown and no arguments, and wait for it to end.
	enum dxr_vendor_run (*run)(void *user, unsigned long *exit_code);
	//! Let go of everything. @p keep: the bytes are good, keep them for another try.
	void (*end)(void *user, bool keep);
	void (*sleep_ms)(unsigned ms);
};

/*!
 * The whole of `vendor-setup`, in order: refuse an elevated process; nothing
 * to do when present; download; hold; size, SHA-256 and signer, all three on
 * the held file; start; and then look again. DXR_GET_OK only when the
 * prerequisite is there afterwards AND its installer did not report a
 * problem. Otherwise DXR_GET_MUST_NOT_ELEVATE, DXR_GET_DOWNLOAD,
 * DXR_GET_VERIFY, DXR_GET_CHILD (not started), DXR_GET_STILL_MISSING,
 * DXR_GET_STILL_RUNNING or DXR_GET_VENDOR_UNSURE.
 */
int
dxr_vendor_setup_run(const struct dxr_vendor_setup *s, const struct dxr_vendor_ops *ops);

#ifdef __cplusplus
}
#endif
