// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: the detached Ed25519 signature of an asset (ADR-064 step 5),
 *         and the base64 / key-id helpers it shares with the catalog check.
 *
 * Platforms with no OS signer check (Linux, and macOS later) do not ask the
 * operating system who signed a package. The signed catalog names, per
 * publisher, the Ed25519 public keys delegated to it
 * (`publishers.<id>.signers.linux-x86_64`), and every asset of such a platform
 * comes with `<asset url>.sig`: base64 of the 64-byte Ed25519 signature over
 * the asset's exact bytes, the encoding of `stable.json.sig`.
 *
 * Portable C with no OS calls beyond stdio, so the unit tests run it on every
 * platform (tests/tests_get_catalog.cpp). The key a signature is checked
 * against comes from get_core.c (@ref dxr_asset_ed25519_key), which also
 * recomputes the key id instead of trusting the catalog's field.
 */

#pragma once

#include "get_core.h"

#include "monocypher-ed25519.h"

#ifdef __cplusplus
extern "C" {
#endif

//! Decodes standard base64 (whitespace skipped, '=' ends). Returns bytes written, or -1.
int
dxr_b64_decode(const char *in, uint8_t *out, int cap);

//! The key id of a raw Ed25519 public key: the first 8 hex digits of its SHA-256.
void
dxr_ed25519_key_id(const uint8_t pub[32], char out[9]);

//! An Ed25519 check over a message that is read in pieces (a package can be hundreds of MB).
struct dxr_ed25519_stream
{
	crypto_sha512_ctx sha;
	uint8_t sig[64];
	uint8_t pub[32];
};

void
dxr_ed25519_stream_init(struct dxr_ed25519_stream *s, const uint8_t sig[64], const uint8_t pub[32]);

void
dxr_ed25519_stream_update(struct dxr_ed25519_stream *s, const void *data, size_t n);

//! true when the signature verifies over everything given to update.
bool
dxr_ed25519_stream_ok(struct dxr_ed25519_stream *s);

/*!
 * Is the file at @p path (UTF-8, opened with stdio) signed by the key the
 * catalog delegates to @p item's publisher for @p asset? @p sig_text is the
 * body of the `.sig` file (NULL: none could be had). Every refusal is
 * DXR_GET_VERIFY, with the reason in @p reason: no signature, a malformed
 * one, a key the publisher was not delegated, a key id that is not its key's,
 * a signature that does not verify, or an unreadable file.
 */
int
dxr_asset_verify_detached(const struct dxr_catalog *c,
                          const cJSON *item,
                          const cJSON *asset,
                          const char *path,
                          const char *sig_text,
                          char *reason,
                          size_t reason_size);

#ifdef __cplusplus
}
#endif
