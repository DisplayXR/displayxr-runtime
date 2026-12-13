// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A licence text as bytes, and how a front end shows exactly those
 *         bytes (dxr-get.md § Third-party licence acceptance).
 *
 * What is accepted is the SHA-256 of the bytes served at `terms_url`. What a
 * person reads must be those bytes, decoded without loss. So the engine hands
 * the bytes over unchanged (base64 in `dxr-get terms --json`) with the
 * encoding it found, and every front end decodes them itself with the same
 * strict rules:
 *
 *  - UTF-8 without a BOM, UTF-8 with a BOM (EF BB BF), or UTF-16 LE / BE with
 *    a BOM (FF FE / FE FF). Nothing else (no BOM-less UTF-16, no legacy code
 *    page: its characters cannot be known for sure).
 *  - Strictly valid: no overlong or truncated UTF-8 sequence, no UTF-16
 *    surrogate in UTF-8, no unpaired surrogate in UTF-16, no odd UTF-16 length.
 *  - No character a screen does not show as itself: NUL (it cuts a C string),
 *    any other C0 control except TAB, LF, CR and FF, DEL, and C1 controls
 *    (U+0080..U+009F). A terminal acts on ESC sequences instead of showing
 *    them, so they could hide or rewrite text.
 *
 * A text that fails is never offered for acceptance: the front end shows why
 * and the prerequisite is not installed.
 *
 * Plain C, no OS calls: compiled into dxr-get, `displayxr-cli catalog` and
 * the unit tests. The Dashboard has a C# twin (Model/LicenceAcceptance.cs,
 * `TermsText`) held to the same fixtures.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! The encodings a licence text may be in. Their words are part of `dxr-get terms --json`.
enum dxr_terms_encoding
{
	DXR_TERMS_ENC_NONE = 0, //!< not one of the below, or not valid in it
	DXR_TERMS_ENC_UTF8,     //!< "utf-8"
	DXR_TERMS_ENC_UTF8_BOM, //!< "utf-8-bom"
	DXR_TERMS_ENC_UTF16LE,  //!< "utf-16le" (with its BOM)
	DXR_TERMS_ENC_UTF16BE,  //!< "utf-16be" (with its BOM)
};

//! The word of @p e ("utf-8", "utf-8-bom", "utf-16le", "utf-16be"); NULL for NONE.
const char *
dxr_terms_encoding_word(enum dxr_terms_encoding e);

//! The encoding a word names; NONE for anything else (case-sensitive).
enum dxr_terms_encoding
dxr_terms_encoding_parse(const char *word);

/*!
 * Decode the licence text @p bytes (@p len) to UTF-8 for display.
 *
 * On success: returns the encoding found, and @p out (when not NULL) gets a
 * malloc'd, NUL-terminated UTF-8 string without the BOM (the caller frees)
 * and @p out_len its length. On failure: returns DXR_TERMS_ENC_NONE, @p out
 * is NULL, and @p why (when not NULL) says what is wrong.
 */
enum dxr_terms_encoding
dxr_terms_decode(const uint8_t *bytes, size_t len, char **out, size_t *out_len, char *why, size_t why_cap);

/*!
 * Base64 (RFC 4648, with padding, no line breaks) of @p len bytes, as a
 * malloc'd NUL-terminated string; NULL when out of memory.
 */
char *
dxr_base64_encode(const uint8_t *data, size_t len);

/*!
 * Decode base64 (RFC 4648 alphabet, padding required, no whitespace). True
 * with @p out malloc'd (the caller frees; never NULL on success, even for 0
 * bytes) and @p out_len set; false for anything that is not canonical base64.
 */
bool
dxr_base64_decode(const char *text, uint8_t **out, size_t *out_len);

/*!
 * "<who> requires accepting <name>'s licence" into @p out: @p who is the item
 * that needs prerequisite @p name (its id). When there is no @p who, or it is
 * @p name itself (any case), the name is not doubled: "<name>'s licence must
 * be accepted". Always NUL-terminated (when @p cap > 0).
 */
void
dxr_terms_requires(char *out, size_t cap, const char *who, const char *name);

#ifdef __cplusplus
}
#endif
