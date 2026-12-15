// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, Windows: the evidence of a licence acceptance that is not
 *         a registry value (dxr-get.md § Third-party licence acceptance): the
 *         kept copy of the accepted text, and who accepted it.
 *
 * Self-contained (no dxr_log, no other dxr-get file) so the Windows unit test
 * compiles it alone.
 */

#pragma once

#include "get_core.h"

#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Keep a copy of the accepted licence text @p text (@p len bytes), whose
 * SHA-256 is @p sha256, at `<root>\DisplayXR\Catalog\AcceptedTerms\<sha256>.txt`
 * (@p root NULL: `%ProgramData%`).
 *
 * The `Catalog` and `AcceptedTerms` folders are given a protected DACL (no
 * inherited entries): full control for SYSTEM and Administrators, read for
 * Users; owner Administrators. A folder on the way that is a reparse point
 * (a junction or link) is refused. The text is written to a temporary file in
 * the same folder, flushed, hashed again, and moved into place; the file in
 * place is hashed once more. A copy already there with the right hash is kept.
 *
 * True with the final path in @p path_out; false with @p why. Needs an
 * elevated process.
 */
bool
dxr_terms_keep_copy(const wchar_t *root,
                    const char *sha256,
                    const void *text,
                    size_t len,
                    wchar_t *path_out,
                    size_t path_cap,
                    char *why,
                    size_t why_cap);

/*!
 * The interactive users of this process's own session (@p own) and of the
 * active console session (@p console), as Windows Terminal Services reports
 * them (WTSQuerySessionInformation: WTSUserName, WTSDomainName). Never from
 * environment variables. Pick one with dxr_accepter_pick().
 */
void
dxr_session_users(struct dxr_session_user *own, struct dxr_session_user *console);

//! The account this process runs as (its token's user, `DOMAIN\user`); false when unknown.
bool
dxr_process_user(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
