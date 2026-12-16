// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: updating an external prerequisite that is present (ADR-064
 *         §6 Amendment 3, docs/specs/runtime/dxr-get.md § Updating a present
 *         prerequisite).
 *
 * Two things, both without OS calls: which of two public builds is the newer
 * one (dxr_vercmp sees only A.B.C, and release candidates share it), and the
 * order of work around the prerequisite's installer. The machine comes in
 * through @ref dxr_update_ops, which the tests fake.
 */

#pragma once

#include "get.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Build identifiers: `<A.B.C>-v<A.B.C>[-rcN|-leiaN][-CHANNEL]+<counter>.<commit>`,
 * e.g. `0.5.2-v0.5.2-rc6-QA+228.afbeab2`. The counter is per platform and not
 * proven to rise, so it never orders anything.
 */

//! What a build is within its A.B.C.
enum dxr_build_kind
{
	DXR_BUILD_RC,    //!< release candidate @ref dxr_build::n
	DXR_BUILD_FINAL, //!< the release itself: newer than every candidate
	DXR_BUILD_LEIA,  //!< an older `-leiaN` public build: no order against the other kinds
};

struct dxr_build
{
	unsigned long base[3];
	enum dxr_build_kind kind;
	unsigned long n; //!< the N of rcN / leiaN, 0 for a final
};

//! Parse @p s in full. false for anything else: a branch build, no release tag, a tag of another version.
bool
dxr_build_parse(const char *s, struct dxr_build *out);

/*!
 * Is @p a established as newer than @p b? false when equal, older, or when the
 * two have no defined order, so "no" never means "older".
 */
bool
dxr_build_newer(const struct dxr_build *a, const struct dxr_build *b);

//! The same release (the counter and the commit are not looked at).
bool
dxr_build_same(const struct dxr_build *a, const struct dxr_build *b);

//! For a person: `0.5.2-rc6`, `0.5.2`.
void
dxr_build_label(const struct dxr_build *b, char *out, size_t cap);

/*
 * The run.
 */

//! Where an update that was started and not verified is remembered (a REG_SZ per prerequisite: the build).
#define DXR_PENDING_UPDATES_KEY "SOFTWARE\\DisplayXR\\Catalog\\PendingUpdates"

struct dxr_update_ops
{
	void *ud;
	//! Is a program or library in the prerequisite's directory held open? @p which names one.
	bool (*in_use)(void *ud, const char *dir, char *which, size_t cap);
	//! Stop the service first, then the hosts it starts (they respawn the other way round). The caller
	//! starts the service again, at every ending, when this ever found one.
	void (*quiesce)(void *ud);
	//! Remember @p build as started; NULL forgets it. false when that could not be written.
	bool (*mark)(void *ud, const char *name, const char *build);
	//! Run the verified installer. DXR_GET_OK or DXR_GET_CHILD.
	int (*run)(void *ud);
	//! The build the machine records now.
	bool (*installed)(void *ud, char *out, size_t cap);
	void (*sleep_ms)(void *ud, unsigned ms);
};

//! How often a held file is looked at again, and how long apart.
#define DXR_UPDATE_IN_USE_TRIES 10
#define DXR_UPDATE_IN_USE_WAIT_MS 500u

/*!
 * Update prerequisite @p name, whose files are in @p dir, to @p build.
 *
 * A held file stops it before anything changes (DXR_GET_IN_USE): a silent
 * installer skips a file it cannot replace and still reports success. From
 * there on the mark is set, and only an update that is verified takes it away:
 * a failed installer, a killed process or a power cut all leave it, and `list`
 * then says the update did not finish and offers it again.
 *
 * Whatever was started while the installer ran is stopped after it, so the
 * service the caller then starts loads the new files and not a mix.
 *
 * DXR_GET_OK only when the installer reported success and the machine then
 * records @p build's release. Otherwise the installer's code, or
 * DXR_GET_NOT_UPDATED.
 */
int
dxr_update_run(const struct dxr_update_ops *ops, const char *name, const char *dir, const char *build);

#ifdef __cplusplus
}
#endif
